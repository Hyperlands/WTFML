/**
 * @file ServerPropertiesForm.cpp
 * @brief 常用字段表 + 值域 + 合回文件（形状与取舍见头文件）。
 */

#include "server/ServerPropertiesForm.hpp"
#include <QCoreApplication>

#include <QHash>
#include <QSet>
#include <QVersionNumber>

namespace ServerPropertiesForm {

namespace {

/// 表里那一格的显示名（`Choice` 那档拿它拼"只能是这几个之一"那句话）。
QString choiceNames(const Field &field) {
    QStringList names;
    names.reserve(field.choices.size());
    for (const Choice &choice : field.choices) {
        names.append(choice.name);
    }
    return names.join(QStringLiteral(" / "));
}

/// 一行小字的候选表（`Choice` 那几档）。
QList<Choice> choicesOf(const QList<QPair<QString, QString>> &pairs) {
    QList<Choice> out;
    out.reserve(pairs.size());
    for (const QPair<QString, QString> &pair : pairs) {
        out.append(Choice{pair.first, pair.second});
    }
    return out;
}

/// Windows 上不能当**目录名 / 文件名**用的那几个字符（和 `ServerRegistry::sanitizeId()` 那张
/// 表同源；这一层是"收不收"，那一层是"洗一洗"，所以两处都写着同一个字符集是有意的）。
bool hasIllegalPathChar(const QString &value) {
    for (const QChar ch : value) {
        if (ch == QLatin1Char('/') || ch == QLatin1Char('\\') || ch == QLatin1Char(':')
            || ch == QLatin1Char('*') || ch == QLatin1Char('?') || ch == QLatin1Char('"')
            || ch == QLatin1Char('<') || ch == QLatin1Char('>') || ch == QLatin1Char('|')
            || ch < QChar(0x20)) {
            return true;
        }
    }
    return false;
}

/// 这一串能不能当一个整数（**严格**：`toInt()` 会把 `"1e3"`、`"10.0"` 静默读成 0，那种
/// "帮你改一改"在这儿是不能接受的，见 `accepts()` 的说明）。
bool strictInt(const QString &text, qlonglong *out) {
    QString body = text;
    bool negative = false;
    if (body.startsWith(QLatin1Char('-')) || body.startsWith(QLatin1Char('+'))) {
        negative = body.startsWith(QLatin1Char('-'));
        body = body.mid(1);
    }
    if (body.isEmpty()) {
        return false;
    }
    for (const QChar ch : body) {
        if (ch < QLatin1Char('0') || ch > QLatin1Char('9')) {
            return false;
        }
    }
    bool ok = false;
    const qlonglong value = body.toLongLong(&ok);
    if (!ok) {
        return false;
    }
    if (out != nullptr) {
        *out = negative ? -value : value;
    }
    return true;
}

/// 开关那几档认得的写法（用户在文件里手写 `yes` / `1` 都是常见的事 —— Minecraft 自己写
/// 出来的一律是 `true`/`false`，但这一格**读**的是用户可能手改过的文件）。
bool switchValue(const QString &raw, bool *out) {
    const QString lowered = raw.trimmed().toLower();
    if (lowered == QStringLiteral("true") || lowered == QStringLiteral("1")
        || lowered == QStringLiteral("yes") || lowered == QStringLiteral("on")) {
        if (out != nullptr) {
            *out = true;
        }
        return true;
    }
    if (lowered == QStringLiteral("false") || lowered == QStringLiteral("0")
        || lowered == QStringLiteral("no") || lowered == QStringLiteral("off")) {
        if (out != nullptr) {
            *out = false;
        }
        return true;
    }
    return false;
}

// 两组枚举的候选顺序与游戏 ID 相同。分别判断两项，允许混合版本的配置。
bool indexedChoice(const Field &field) {
    return field.key == QLatin1String("difficulty") || field.key == QLatin1String("gamemode");
}

bool numericId(const QString &value) {
    return value.size() == 1 && value.at(0) >= QLatin1Char('0') && value.at(0) <= QLatin1Char('9');
}

int choiceIndex(const Field &field, const QString &value) {
    if (indexedChoice(field)) {
        if (numericId(value)) {
            const int id = value.at(0).digitValue();
            return id < field.choices.size() ? id : -1;
        }
        // 采用数字写法后，仍能接收调用方传入的规范名称。
        if (const Field *named = fieldFor(field.key)) {
            for (int i = 0; i < named->choices.size(); ++i) {
                if (named->choices.at(i).token.compare(value, Qt::CaseInsensitive) == 0) return i;
            }
        }
        return -1;
    }
    for (int i = 0; i < field.choices.size(); ++i) {
        if (field.choices.at(i).token.compare(value, Qt::CaseInsensitive) == 0) return i;
    }
    return -1;
}

bool useNumericIds(const ServerModel::Properties &properties, const QString &key, const QString &version) {
    const auto game = QVersionNumber::fromString(version);
    if (game.segmentCount() >= 2 && game.majorVersion() == 1 && game.minorVersion() < 13) return true;
    const auto current = properties.value(key).trimmed();
    if (numericId(current)) return true;
    if (game.segmentCount() >= 2) return false;
    // 版本未知时已有的合法名称优先。值缺失或损坏时，沿用另一项的数字写法。
    if (const Field *field = fieldFor(key); field && choiceIndex(*field, current) >= 0) return false;
    const auto peer = key == QLatin1String("difficulty") ? QStringLiteral("gamemode") : QStringLiteral("difficulty");
    return numericId(properties.value(peer).trimmed());
}

}  // namespace

const QList<Field> &commonFields() {
    // 顺序就是界面上从上到下的顺序：**先日常**（简介 / 端口 / 人数 / 难度…）、再**规则**
    // （正版验证 / 白名单 / PVP…）、最后**性能**（视距那几项）。前两组是用户建完服就想去
    // 调的，最后那几项是"卡了才来调"的。
    static const QList<Field> fields = {
        // ---------- 日常 ----------
        // `preview = true`：这一格下面挂一条"照游戏里画出来"的样子（`§` 码、两行）。
        Field{QStringLiteral("motd"), QCoreApplication::translate("ServerPropertiesForm", "服务器简介"),
              QCoreApplication::translate("ServerPropertiesForm", "服务器列表中的显示文字"),
              Kind::Text, QStringLiteral("A Minecraft Server"), 0, 0, {}, false, true},
        Field{QStringLiteral("server-port"), QCoreApplication::translate("ServerPropertiesForm", "端口"),
              QCoreApplication::translate("ServerPropertiesForm", "玩家连接使用的端口；需在路由器上转发"),
              Kind::Number, QStringLiteral("25565"), 1, 65535, {}, false},
        Field{QStringLiteral("max-players"), QCoreApplication::translate("ServerPropertiesForm", "最多在线人数"),
              QCoreApplication::translate("ServerPropertiesForm", "同时在线人数上限，超出者无法加入"),
              Kind::Number, QStringLiteral("20"), 1, 1000, {}, false},
        Field{QStringLiteral("difficulty"), QCoreApplication::translate("ServerPropertiesForm", "难度"),
              QCoreApplication::translate("ServerPropertiesForm", "影响怪物伤害与饥饿消耗速度"),
              Kind::Choice, QStringLiteral("easy"), 0, 0,
              choicesOf({{QStringLiteral("peaceful"), QCoreApplication::translate("ServerPropertiesForm", "和平")},
                         {QStringLiteral("easy"), QCoreApplication::translate("ServerPropertiesForm", "简单")},
                         {QStringLiteral("normal"), QCoreApplication::translate("ServerPropertiesForm", "普通")},
                         {QStringLiteral("hard"), QCoreApplication::translate("ServerPropertiesForm", "困难")}}),
              false},
        Field{QStringLiteral("gamemode"), QCoreApplication::translate("ServerPropertiesForm", "默认游戏模式"),
              QCoreApplication::translate("ServerPropertiesForm", "新玩家首次加入时的游戏模式"),
              Kind::Choice, QStringLiteral("survival"), 0, 0,
              choicesOf({{QStringLiteral("survival"), QCoreApplication::translate("ServerPropertiesForm", "生存")},
                         {QStringLiteral("creative"), QCoreApplication::translate("ServerPropertiesForm", "创造")},
                         {QStringLiteral("adventure"), QCoreApplication::translate("ServerPropertiesForm", "冒险")},
                         {QStringLiteral("spectator"), QCoreApplication::translate("ServerPropertiesForm", "旁观")}}),
              false},
        Field{QStringLiteral("hardcore"), QCoreApplication::translate("ServerPropertiesForm", "极限模式"),
              QCoreApplication::translate("ServerPropertiesForm", "开启后死亡一次即无法再进入该世界"),
              Kind::Switch, QStringLiteral("false"), 0, 0, {}, false},
        Field{QStringLiteral("level-name"), QCoreApplication::translate("ServerPropertiesForm", "世界目录名"),
              QCoreApplication::translate("ServerPropertiesForm", "世界数据所在的文件夹；修改等同于切换世界"),
              Kind::Text, QStringLiteral("world"), 0, 0, {}, true},
        Field{QStringLiteral("level-seed"), QCoreApplication::translate("ServerPropertiesForm", "地图种子"),
              QCoreApplication::translate("ServerPropertiesForm", "仅在世界首次生成时使用；已有世界修改无效"),
              Kind::Text, QString(), 0, 0, {}, false},
        // ---------- 资源包（选本地 zip、算 SHA-1；地址得用户自己托管） ----------
        Field{QStringLiteral("resource-pack"), QCoreApplication::translate("ServerPropertiesForm", "资源包地址"),
              QCoreApplication::translate("ServerPropertiesForm", "玩家可访问的 http(s) 链接；本机路径对其他玩家无效"),
              Kind::Text, QString(), 0, 0, {}, false},
        // `zipPick = true`：这一格旁边摆一颗「选择本地 zip…」，按 SHA-1 填进来。
        Field{QStringLiteral("resource-pack-sha1"), QCoreApplication::translate("ServerPropertiesForm", "资源包 SHA-1"),
              QCoreApplication::translate("ServerPropertiesForm", "该 ZIP 文件的 SHA-1；可选择本地 ZIP 文件计算"),
              Kind::Text, QString(), 0, 0, {}, false, false, true},
        // ---------- 规则 ----------
        Field{QStringLiteral("online-mode"), QCoreApplication::translate("ServerPropertiesForm", "正版验证"),
              QCoreApplication::translate("ServerPropertiesForm", "开启后仅允许正版账号加入；关闭后玩家可冒用他人名称"),
              Kind::Switch, QStringLiteral("true"), 0, 0, {}, false},
        Field{QStringLiteral("white-list"), QCoreApplication::translate("ServerPropertiesForm", "白名单"),
              QCoreApplication::translate("ServerPropertiesForm", "仅允许白名单中的玩家加入，可在「玩家 → 白名单」中管理"),
              Kind::Switch, QStringLiteral("false"), 0, 0, {}, false},
        Field{QStringLiteral("pvp"), QCoreApplication::translate("ServerPropertiesForm", "玩家互相伤害"),
              QCoreApplication::translate("ServerPropertiesForm", "关闭后玩家之间无法互相伤害（怪物不受影响）"),
              Kind::Switch, QStringLiteral("true"), 0, 0, {}, false},
        Field{QStringLiteral("allow-flight"), QCoreApplication::translate("ServerPropertiesForm", "允许飞行"),
              QCoreApplication::translate("ServerPropertiesForm", "关闭时，被判定为飞行的玩家会被踢出"),
              Kind::Switch, QStringLiteral("false"), 0, 0, {}, false},
        Field{QStringLiteral("allow-nether"), QCoreApplication::translate("ServerPropertiesForm", "允许去下界"),
              QCoreApplication::translate("ServerPropertiesForm", "关闭后下界传送门无法使用"),
              Kind::Switch, QStringLiteral("true"), 0, 0, {}, false},
        Field{QStringLiteral("spawn-monsters"), QCoreApplication::translate("ServerPropertiesForm", "刷怪"),
              QCoreApplication::translate("ServerPropertiesForm", "关闭后世界不生成怪物（和平难度下同样不生成）"),
              Kind::Switch, QStringLiteral("true"), 0, 0, {}, false},
        Field{QStringLiteral("enable-command-block"), QCoreApplication::translate("ServerPropertiesForm", "允许命令方块"),
              QCoreApplication::translate("ServerPropertiesForm", "是否允许使用命令方块与命令方块矿车"),
              Kind::Switch, QStringLiteral("false"), 0, 0, {}, false},
        Field{QStringLiteral("spawn-protection"), QCoreApplication::translate("ServerPropertiesForm", "出生点保护半径"),
              QCoreApplication::translate("ServerPropertiesForm", "出生点周围的保护半径；非管理员无法破坏（0 = 关闭）"),
              Kind::Number, QStringLiteral("16"), 0, 1000, {}, false},
        // ---------- 性能 ----------
        Field{QStringLiteral("view-distance"), QCoreApplication::translate("ServerPropertiesForm", "视距"),
              QCoreApplication::translate("ServerPropertiesForm", "玩家可视距离；增大将显著增加内存与带宽占用"),
              Kind::Number, QStringLiteral("10"), 3, 32, {}, false},
        Field{QStringLiteral("simulation-distance"), QCoreApplication::translate("ServerPropertiesForm", "模拟距离"),
              QCoreApplication::translate("ServerPropertiesForm", "该距离内的生物与方块会进行模拟"),
              Kind::Number, QStringLiteral("10"), 3, 32, {}, false},
        Field{QStringLiteral("player-idle-timeout"), QCoreApplication::translate("ServerPropertiesForm", "挂机踢出（分钟）"),
              QCoreApplication::translate("ServerPropertiesForm", "玩家无操作超过该时长后踢出；0 = 不踢出"),
              Kind::Number, QStringLiteral("0"), 0, 1440, {}, false},
    };
    return fields;
}

QList<Field> fieldsFor(const ServerModel::Properties &properties, const QString &gameVersion) {
    QList<Field> fields = commonFields();
    for (Field &field : fields) {
        if (!indexedChoice(field) || !useNumericIds(properties, field.key, gameVersion)) continue;
        field.fallback = QString::number(choiceIndex(field, field.fallback));
        for (int i = 0; i < field.choices.size(); ++i) field.choices[i].token = QString::number(i);
    }
    return fields;
}

const ExtraField *extraFieldFor(const QString &key) {
    // 可选项随服务端版本和实现变化，只描述已有键，不补写缺省值。
    static const QHash<QString, ExtraField> fields{
        {QStringLiteral("generator-settings"),
         {QCoreApplication::translate("ServerPropertiesForm", "世界生成设置"),
          QCoreApplication::translate("ServerPropertiesForm", "自定义世界生成参数，具体格式取决于版本与世界类型")}},
        {QStringLiteral("op-permission-level"),
         {QCoreApplication::translate("ServerPropertiesForm", "管理员权限等级"),
          QCoreApplication::translate("ServerPropertiesForm", "新管理员的默认权限，从 1 到 4 逐级增加")}},
        {QStringLiteral("enable-query"),
         {QCoreApplication::translate("ServerPropertiesForm", "启用 Query 查询"),
          QCoreApplication::translate("ServerPropertiesForm", "允许外部工具通过 UDP 查询服务器信息"), true}},
        {QStringLiteral("prevent-proxy-connections"),
         {QCoreApplication::translate("ServerPropertiesForm", "防止代理连接"),
          QCoreApplication::translate("ServerPropertiesForm", "验证登录时检查玩家连接来源，使用代理时可能无法加入"), true}},
        {QStringLiteral("max-world-size"),
         {QCoreApplication::translate("ServerPropertiesForm", "最大世界半径"),
          QCoreApplication::translate("ServerPropertiesForm", "世界边界距坐标原点的最大距离，单位为方块")}},
        {QStringLiteral("level-type"),
         {QCoreApplication::translate("ServerPropertiesForm", "世界类型"),
          QCoreApplication::translate("ServerPropertiesForm", "生成新世界时使用的地形类型，名称随版本而异")}},
        {QStringLiteral("enable-rcon"),
         {QCoreApplication::translate("ServerPropertiesForm", "启用 RCON"),
          QCoreApplication::translate("ServerPropertiesForm", "允许远程执行控制台命令，请仅在可信网络中使用"), true}},
        {QStringLiteral("force-gamemode"),
         {QCoreApplication::translate("ServerPropertiesForm", "强制默认游戏模式"),
          QCoreApplication::translate("ServerPropertiesForm", "玩家每次加入时都切换为默认游戏模式"), true}},
        {QStringLiteral("server-ip"),
         {QCoreApplication::translate("ServerPropertiesForm", "监听地址"),
          QCoreApplication::translate("ServerPropertiesForm", "留空时监听所有本机网络接口")}},
        {QStringLiteral("network-compression-threshold"),
         {QCoreApplication::translate("ServerPropertiesForm", "网络压缩阈值"),
          QCoreApplication::translate("ServerPropertiesForm", "达到该字节数的数据包会压缩，负值关闭压缩")}},
        {QStringLiteral("max-build-height"),
         {QCoreApplication::translate("ServerPropertiesForm", "最大建造高度"),
          QCoreApplication::translate("ServerPropertiesForm", "旧版世界允许放置方块的高度上限")}},
        {QStringLiteral("spawn-npcs"),
         {QCoreApplication::translate("ServerPropertiesForm", "生成村民"),
          QCoreApplication::translate("ServerPropertiesForm", "允许在世界中生成村民"), true}},
        {QStringLiteral("spawn-animals"),
         {QCoreApplication::translate("ServerPropertiesForm", "生成动物"),
          QCoreApplication::translate("ServerPropertiesForm", "允许在世界中生成动物"), true}},
        {QStringLiteral("snooper-enabled"),
         {QCoreApplication::translate("ServerPropertiesForm", "发送统计信息"),
          QCoreApplication::translate("ServerPropertiesForm", "旧版服务端向 Mojang 发送运行统计的开关"), true}},
        {QStringLiteral("max-tick-time"),
         {QCoreApplication::translate("ServerPropertiesForm", "单刻耗时上限"),
          QCoreApplication::translate("ServerPropertiesForm", "单个游戏刻超出指定毫秒数时终止服务端，-1 表示关闭监视")}},
        {QStringLiteral("generate-structures"),
         {QCoreApplication::translate("ServerPropertiesForm", "生成结构"),
          QCoreApplication::translate("ServerPropertiesForm", "在新生成的区块中生成村庄等结构"), true}},
        {QStringLiteral("accepts-transfers"),
         {QCoreApplication::translate("ServerPropertiesForm", "接受转服"),
          QCoreApplication::translate("ServerPropertiesForm", "允许玩家从其他服务器转入"), true}},
        {QStringLiteral("allowed-connection-ids"),
         {QCoreApplication::translate("ServerPropertiesForm", "允许的连接标识"),
          QCoreApplication::translate("ServerPropertiesForm", "允许连接的标识列表，按当前服务端的格式填写")}},
        {QStringLiteral("broadcast-console-to-ops"),
         {QCoreApplication::translate("ServerPropertiesForm", "向管理员广播控制台消息"),
          QCoreApplication::translate("ServerPropertiesForm", "将控制台命令的反馈发送给在线管理员"), true}},
        {QStringLiteral("broadcast-rcon-to-ops"),
         {QCoreApplication::translate("ServerPropertiesForm", "向管理员广播 RCON 消息"),
          QCoreApplication::translate("ServerPropertiesForm", "将远程命令的反馈发送给在线管理员"), true}},
        {QStringLiteral("bug-report-link"),
         {QCoreApplication::translate("ServerPropertiesForm", "问题反馈链接"),
          QCoreApplication::translate("ServerPropertiesForm", "提供给玩家的服务器问题反馈页面地址")}},
        {QStringLiteral("chat-spam-threshold-seconds"),
         {QCoreApplication::translate("ServerPropertiesForm", "聊天刷屏阈值"),
          QCoreApplication::translate("ServerPropertiesForm", "判定聊天消息过于频繁的时间阈值，单位为秒")}},
        {QStringLiteral("command-spam-threshold-seconds"),
         {QCoreApplication::translate("ServerPropertiesForm", "命令刷屏阈值"),
          QCoreApplication::translate("ServerPropertiesForm", "判定命令过于频繁的时间阈值，单位为秒")}},
        {QStringLiteral("debug"),
         {QCoreApplication::translate("ServerPropertiesForm", "调试模式"),
          QCoreApplication::translate("ServerPropertiesForm", "输出更多调试信息，可能增加日志体积"), true}},
        {QStringLiteral("enable-code-of-conduct"),
         {QCoreApplication::translate("ServerPropertiesForm", "启用行为准则"),
          QCoreApplication::translate("ServerPropertiesForm", "让玩家加入时确认服务器行为准则"), true}},
        {QStringLiteral("enable-jmx-monitoring"),
         {QCoreApplication::translate("ServerPropertiesForm", "启用 JMX 监控"),
          QCoreApplication::translate("ServerPropertiesForm", "通过 Java 管理接口提供服务端运行指标"), true}},
        {QStringLiteral("enable-legacy-status"),
         {QCoreApplication::translate("ServerPropertiesForm", "允许旧版状态查询"),
          QCoreApplication::translate("ServerPropertiesForm", "响应旧版客户端的服务器状态查询"), true}},
        {QStringLiteral("enable-status"),
         {QCoreApplication::translate("ServerPropertiesForm", "允许状态查询"),
          QCoreApplication::translate("ServerPropertiesForm", "在多人游戏列表中显示服务器状态"), true}},
        {QStringLiteral("enforce-secure-profile"),
         {QCoreApplication::translate("ServerPropertiesForm", "强制安全档案"),
          QCoreApplication::translate("ServerPropertiesForm", "仅允许使用有效签名档案密钥的玩家加入"), true}},
        {QStringLiteral("enforce-whitelist"),
         {QCoreApplication::translate("ServerPropertiesForm", "强制执行白名单"),
          QCoreApplication::translate("ServerPropertiesForm", "重载白名单时踢出不再符合条件的玩家"), true}},
        {QStringLiteral("entity-broadcast-range-percentage"),
         {QCoreApplication::translate("ServerPropertiesForm", "实体追踪距离比例"),
          QCoreApplication::translate("ServerPropertiesForm", "按百分比调整向玩家发送实体更新的距离")}},
        {QStringLiteral("function-permission-level"),
         {QCoreApplication::translate("ServerPropertiesForm", "函数权限等级"),
          QCoreApplication::translate("ServerPropertiesForm", "数据包函数执行命令时使用的权限等级")}},
        {QStringLiteral("hide-online-players"),
         {QCoreApplication::translate("ServerPropertiesForm", "隐藏在线玩家列表"),
          QCoreApplication::translate("ServerPropertiesForm", "状态查询仅显示人数，不返回玩家名称"), true}},
        {QStringLiteral("initial-disabled-packs"),
         {QCoreApplication::translate("ServerPropertiesForm", "初始禁用的数据包"),
          QCoreApplication::translate("ServerPropertiesForm", "新建世界时禁用的数据包列表")}},
        {QStringLiteral("initial-enabled-packs"),
         {QCoreApplication::translate("ServerPropertiesForm", "初始启用的数据包"),
          QCoreApplication::translate("ServerPropertiesForm", "新建世界时启用的数据包列表")}},
        {QStringLiteral("key-rotation-period-seconds"),
         {QCoreApplication::translate("ServerPropertiesForm", "密钥轮换周期"),
          QCoreApplication::translate("ServerPropertiesForm", "自动更换密钥的时间间隔，单位为秒")}},
        {QStringLiteral("log-ips"),
         {QCoreApplication::translate("ServerPropertiesForm", "记录 IP 地址"),
          QCoreApplication::translate("ServerPropertiesForm", "允许将玩家的 IP 地址写入服务端日志"), true}},
        {QStringLiteral("management-server-allowed-origins"),
         {QCoreApplication::translate("ServerPropertiesForm", "管理接口允许的来源"),
          QCoreApplication::translate("ServerPropertiesForm", "允许访问管理接口的来源列表")}},
        {QStringLiteral("management-server-enabled"),
         {QCoreApplication::translate("ServerPropertiesForm", "启用管理接口"),
          QCoreApplication::translate("ServerPropertiesForm", "允许外部工具管理服务端，请限制访问范围"), true}},
        {QStringLiteral("management-server-host"),
         {QCoreApplication::translate("ServerPropertiesForm", "管理接口监听地址"),
          QCoreApplication::translate("ServerPropertiesForm", "管理接口绑定的本地网络地址")}},
        {QStringLiteral("management-server-port"),
         {QCoreApplication::translate("ServerPropertiesForm", "管理接口端口"),
          QCoreApplication::translate("ServerPropertiesForm", "外部工具连接管理接口时使用的端口")}},
        {QStringLiteral("management-server-secret"),
         {QCoreApplication::translate("ServerPropertiesForm", "管理接口密钥"),
          QCoreApplication::translate("ServerPropertiesForm", "管理接口的身份验证凭据，请勿分享")}},
        {QStringLiteral("management-server-tls-enabled"),
         {QCoreApplication::translate("ServerPropertiesForm", "管理接口 TLS 加密"),
          QCoreApplication::translate("ServerPropertiesForm", "加密管理工具与服务端之间的连接"), true}},
        {QStringLiteral("management-server-tls-keystore"),
         {QCoreApplication::translate("ServerPropertiesForm", "管理接口密钥库"),
          QCoreApplication::translate("ServerPropertiesForm", "保存 TLS 证书和私钥的密钥库路径")}},
        {QStringLiteral("management-server-tls-keystore-password"),
         {QCoreApplication::translate("ServerPropertiesForm", "管理接口密钥库密码"),
          QCoreApplication::translate("ServerPropertiesForm", "用于读取 TLS 密钥库的密码，请勿分享")}},
        {QStringLiteral("max-chained-neighbor-updates"),
         {QCoreApplication::translate("ServerPropertiesForm", "连锁更新上限"),
          QCoreApplication::translate("ServerPropertiesForm", "限制一系列相邻方块更新的次数")}},
        {QStringLiteral("pause-when-empty-seconds"),
         {QCoreApplication::translate("ServerPropertiesForm", "无人时暂停"),
          QCoreApplication::translate("ServerPropertiesForm", "最后一名玩家离开后，等待多少秒暂停游戏")}},
        {QStringLiteral("query.port"),
         {QCoreApplication::translate("ServerPropertiesForm", "Query 查询端口"),
          QCoreApplication::translate("ServerPropertiesForm", "接收服务器信息查询的 UDP 端口")}},
        {QStringLiteral("rate-limit"),
         {QCoreApplication::translate("ServerPropertiesForm", "数据包速率限制"),
          QCoreApplication::translate("ServerPropertiesForm", "限制玩家每秒发送的数据包数量，0 表示不限制")}},
        {QStringLiteral("rcon.password"),
         {QCoreApplication::translate("ServerPropertiesForm", "RCON 密码"),
          QCoreApplication::translate("ServerPropertiesForm", "远程控制台的登录密码，请勿分享")}},
        {QStringLiteral("rcon.port"),
         {QCoreApplication::translate("ServerPropertiesForm", "RCON 端口"),
          QCoreApplication::translate("ServerPropertiesForm", "远程控制台连接使用的端口")}},
        {QStringLiteral("region-file-compression"),
         {QCoreApplication::translate("ServerPropertiesForm", "区域文件压缩方式"),
          QCoreApplication::translate("ServerPropertiesForm", "保存世界区块数据时使用的压缩算法")}},
        {QStringLiteral("require-resource-pack"),
         {QCoreApplication::translate("ServerPropertiesForm", "强制使用服务器资源包"),
          QCoreApplication::translate("ServerPropertiesForm", "拒绝资源包的玩家无法加入"), true}},
        {QStringLiteral("resource-pack-id"),
         {QCoreApplication::translate("ServerPropertiesForm", "资源包标识"),
          QCoreApplication::translate("ServerPropertiesForm", "用于区分服务器资源包的 UUID")}},
        {QStringLiteral("resource-pack-prompt"),
         {QCoreApplication::translate("ServerPropertiesForm", "资源包提示"),
          QCoreApplication::translate("ServerPropertiesForm", "玩家收到资源包请求时显示的自定义消息")}},
        {QStringLiteral("status-contact-details"),
         {QCoreApplication::translate("ServerPropertiesForm", "服务器联系信息"),
          QCoreApplication::translate("ServerPropertiesForm", "在服务器状态中提供的联系方式")}},
        {QStringLiteral("status-heartbeat-interval"),
         {QCoreApplication::translate("ServerPropertiesForm", "状态心跳间隔"),
          QCoreApplication::translate("ServerPropertiesForm", "发送服务器状态心跳的时间间隔")}},
        {QStringLiteral("sync-chunk-writes"),
         {QCoreApplication::translate("ServerPropertiesForm", "同步写入区块"),
          QCoreApplication::translate("ServerPropertiesForm", "区块保存时等待写入完成，可能影响磁盘性能"), true}},
        {QStringLiteral("text-filtering-config"),
         {QCoreApplication::translate("ServerPropertiesForm", "文本过滤配置"),
          QCoreApplication::translate("ServerPropertiesForm", "文本过滤服务的连接设置，可能包含凭据")}},
        {QStringLiteral("text-filtering-version"),
         {QCoreApplication::translate("ServerPropertiesForm", "文本过滤版本"),
          QCoreApplication::translate("ServerPropertiesForm", "文本过滤服务使用的协议版本")}},
        {QStringLiteral("use-native-transport"),
         {QCoreApplication::translate("ServerPropertiesForm", "使用原生网络传输"),
          QCoreApplication::translate("ServerPropertiesForm", "在支持的平台上使用系统原生网络接口"), true}},
        {QStringLiteral("resource-pack-hash"),
         {QCoreApplication::translate("ServerPropertiesForm", "旧版资源包校验值"),
          QCoreApplication::translate("ServerPropertiesForm", "旧版服务端校验资源包所用的 SHA-1")}},
        {QStringLiteral("announce-player-achievements"),
         {QCoreApplication::translate("ServerPropertiesForm", "广播玩家成就"),
          QCoreApplication::translate("ServerPropertiesForm", "旧版服务端向其他玩家公布获得的成就"), true}},
    };
    const auto found = fields.constFind(key.toLower());
    return found == fields.cend() ? nullptr : &found.value();
}

const Field *fieldFor(const QString &key) {
    for (const Field &field : commonFields()) {
        if (field.key.compare(key, Qt::CaseInsensitive) == 0) {
            return &field;
        }
    }
    return nullptr;
}

QStringList knownKeys() {
    QStringList keys;
    keys.reserve(commonFields().size());
    for (const Field &field : commonFields()) {
        keys.append(field.key);
    }
    return keys;
}

QString valueOf(const ServerModel::Properties &properties, const Field &field) {
    // `value()` 自己带缺省：这一项文件里没有 ⇒ 回 `fallback`（那一格为什么不能用空串，
    // 见 `Field::fallback` 那段）。
    const auto raw = properties.value(field.key, field.fallback).trimmed();
    if (field.kind == Kind::Choice) {
        const int index = choiceIndex(field, raw);
        if (index >= 0) return field.choices.at(index).token;
    }
    return raw;
}

bool isInFile(const ServerModel::Properties &properties, const Field &field) {
    return properties.contains(field.key);
}

bool accepts(const Field &field, const QString &raw, QString *normalized, QString *problem) {
    if (normalized != nullptr) {
        normalized->clear();
    }
    if (problem != nullptr) {
        problem->clear();
    }
    const auto fail = [problem](const QString &text) {
        if (problem != nullptr) {
            *problem = text;
        }
        return false;
    };

    const QString trimmed = raw.trimmed();
    // 换行会把这一项切成两行 —— 落盘之后那一份 `server.properties` 就再也解不回来了
    // （下面那半截会变成一个**没有值的键**）。四种控件一律挡在这儿。
    if (trimmed.contains(QLatin1Char('\n')) || trimmed.contains(QLatin1Char('\r'))) {
        return fail(QObject::tr("输入不能包含换行。"));
    }

    switch (field.kind) {
    case Kind::Text:
        if (field.dirName) {
            if (trimmed.isEmpty()) {
                return fail(QObject::tr("世界目录名不能为空。"));
            }
            if (trimmed == QStringLiteral(".") || trimmed == QStringLiteral("..")) {
                return fail(QObject::tr("「%1」不能用作目录名。").arg(trimmed));
            }
            if (hasIllegalPathChar(trimmed)) {
                return fail(QObject::tr("世界目录名不能包含 / \\ : * ? \" < > | 等字符（将用作文件夹名）。"));
            }
        }
        if (normalized != nullptr) {
            *normalized = trimmed;
        }
        return true;

    case Kind::Number: {
        qlonglong value = 0;
        if (!strictInt(trimmed, &value)) {
            return fail(QObject::tr("请输入整数（%1 ~ %2）。")
                            .arg(field.min)
                            .arg(field.max));
        }
        if (value < field.min || value > field.max) {
            return fail(QObject::tr("超出范围：该项只接受 %1 ~ %2（游戏自身的范围）。")
                            .arg(field.min)
                            .arg(field.max));
        }
        if (normalized != nullptr) {
            *normalized = QString::number(value);
        }
        return true;
    }

    case Kind::Switch: {
        bool on = false;
        if (!switchValue(trimmed, &on)) {
            return fail(QObject::tr("该项仅支持开启或关闭。"));
        }
        if (normalized != nullptr) {
            *normalized = on ? QStringLiteral("true") : QStringLiteral("false");
        }
        return true;
    }

    case Kind::Choice: {
        const int index = choiceIndex(field, trimmed);
        if (index < 0) return fail(QObject::tr("只能为以下之一：%1。").arg(choiceNames(field)));
        if (normalized != nullptr) *normalized = field.choices.at(index).token;
        return true;
    }
    }
    return fail(QObject::tr("无法识别该项的值。"));
}

Values valuesOf(const ServerModel::Properties &properties, const QList<Field> &fields) {
    Values values;
    values.reserve(fields.size());
    for (const Field &field : fields) {
        values.append({field.key, valueOf(properties, field)});
    }
    return values;
}

int applyEdits(ServerModel::Properties &properties, const Values &edits, const QString &gameVersion) {
    int changed = 0;
    const auto fields = fieldsFor(properties, gameVersion);
    for (const QPair<QString, QString> &edit : edits) {
        const Field *field = nullptr;
        for (const auto &candidate : fields) {
            if (candidate.key.compare(edit.first, Qt::CaseInsensitive) == 0) {
                field = &candidate;
                break;
            }
        }
        if (field == nullptr) {
            // 其他属性来自原文，允许修改现有值并保留键名及顺序。
            if (properties.contains(edit.first) && properties.setValue(edit.first, edit.second)) ++changed;
            continue;
        }
        QString normalized;
        QString problem;
        if (!accepts(*field, edit.second, &normalized, &problem)) {
            // 值不合法就**跳过**、绝不写进去：这一条是给"调用方忘了先过 `accepts()`"准备的
            // 兜底（界面上要在保存之前就把话说出来，而不是等到写盘那一步）。
            continue;
        }
        if (properties.setValue(field->key, normalized)) {
            ++changed;
        }
    }
    return changed;
}

QList<ValueProblem> problemsIn(const ServerModel::Properties &properties, const QString &gameVersion) {
    QList<ValueProblem> problems;
    for (const Field &field : fieldsFor(properties, gameVersion)) {
        if (!isInFile(properties, field)) {
            continue;  // 缺省值按定义就是合法的（见那个函数头那段 NOTE）
        }
        const QString raw = properties.value(field.key);
        QString normalized;
        QString problem;
        if (!accepts(field, raw, &normalized, &problem)) {
            problems.append(ValueProblem{field.key, field.label, raw, problem, field.fallback});
        }
    }
    return problems;
}

QStringList duplicateKeys(const ServerModel::Properties &properties) {
    // 键 → 见到过的值（小写键做身份：Java 的 Properties 键是大小写敏感的，但用户手写出来的
    // `Server-Port` 十有八九是想写 `server-port` —— 那种情形报出来更有用）。
    QStringList order;
    QHash<QString, QStringList> seen;
    for (const ServerModel::Properties::Line &line : properties.lines) {
        if (line.key.isEmpty()) {
            continue;
        }
        const QString lowered = line.key.toLower();
        if (!seen.contains(lowered)) {
            order.append(lowered);
        }
        seen[lowered].append(line.value);
    }
    QStringList duplicates;
    for (const QString &key : order) {
        const QStringList values = seen.value(key);
        if (values.size() < 2) {
            continue;
        }
        bool differing = false;
        for (const QString &value : values) {
            if (value != values.first()) {
                differing = true;
                break;
            }
        }
        if (differing) {
            duplicates.append(key);
        }
    }
    return duplicates;
}

QStringList extraKeys(const ServerModel::Properties &properties) {
    const QStringList known = knownKeys();
    QSet<QString> loweredKnown;
    for (const QString &key : known) {
        loweredKnown.insert(key.toLower());
    }
    QStringList unknown;
    QSet<QString> seen;
    for (const ServerModel::Properties::Line &line : properties.lines) {
        if (line.key.isEmpty()) {
            continue;
        }
        const QString lowered = line.key.toLower();
        if (loweredKnown.contains(lowered) || seen.contains(lowered)) {
            continue;
        }
        seen.insert(lowered);
        unknown.append(line.key);
    }
    return unknown;
}

QStringList unknownKeys(const ServerModel::Properties &properties) {
    QStringList unknown;
    for (const auto &key : extraKeys(properties)) {
        if (!extraFieldFor(key)) unknown.append(key);
    }
    return unknown;
}

QString worldDirName(const ServerModel::Properties &properties) {
    const Field *field = fieldFor(QStringLiteral("level-name"));
    if (field == nullptr) {
        return QString();
    }
    QString normalized;
    QString problem;
    // 值不合法时回**空串**而不是硬拼一个 `world`：调用方要靠"空"这件事去拒绝备份 / 恢复
    // （拿一个看不懂的值去拼路径，等着的就是"备份到了别的目录里"这种事故）。
    if (!accepts(*field, valueOf(properties, *field), &normalized, &problem)) {
        return QString();
    }
    return normalized;
}

}  // namespace ServerPropertiesForm
