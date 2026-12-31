/**
 * @file ScaffoldingCode.hpp
 * @brief Scaffolding 联机房间码（`U/NNNN-NNNN-SSSS-SSSS`）的生成、校验与派生。
 *
 * 码里没有有效期、房主地址或端口：网络名与密钥由码本身推导，房主端口由 EasyTier 的
 * hostname（`scaffolding-mc-server-<port>`）表达。这样能和陶瓦 / HMCL / PCL 的联机
 * 房间互通，也符合 Scaffolding 协议对房间码的约束。
 *
 * 约束（来自 Scaffolding 协议）：
 * - N 与 S 是去掉 I、O 的大写字母与数字，共 33 个符号；
 * - 16 个符号按小端序拼成的大整数必须能被 7 整除；
 * - 网络名 `scaffolding-mc-<NNNN-NNNN>`，密钥 `<SSSS-SSSS>`。
 */
#pragma once

#include <QString>
#include <QtGlobal>

namespace Network {

/// 从一个房间码派生的联机参数。
struct ScaffoldingRoom {
    QString code;           ///< 规范化后的 `U/NNNN-NNNN-SSSS-SSSS`
    QString networkName;    ///< `scaffolding-mc-NNNN-NNNN`
    QString networkSecret;  ///< `SSSS-SSSS`
};

class ScaffoldingCode {
public:
    /// 生成一个满足「能被 7 整除」约束的房间码；失败返回空串并写 problem。
    static QString generate(QString *problem = nullptr);

    /// 校验格式、字符集与整除约束。problem 里是给玩家看的短句。
    static bool validate(const QString &code, QString *problem = nullptr);

    /// 校验并派生网络名与密钥。失败返回空结构。
    static ScaffoldingRoom parse(const QString &code, QString *problem = nullptr);

    /// 去掉空白、补齐前缀、统一大写；不判断合法性。
    static QString normalize(const QString &code);

    /// 房主在 EasyTier 里的 hostname：`scaffolding-mc-server-<port>`。
    static QString centerHostname(quint16 port);

    /// 从 hostname 解出房主端口；不是这种 hostname 或端口不合法时返回 false。
    static bool centerPortFromHostname(const QString &hostname, quint16 *port);
};

}  // namespace Network
