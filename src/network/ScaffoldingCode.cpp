/**
 * @file ScaffoldingCode.cpp
 * @brief 房间码的符号表、整除约束与派生。
 */

#include "ScaffoldingCode.hpp"

#include <QCoreApplication>
#include <QRegularExpression>
#include <QRandomGenerator>

namespace Network {
namespace {

/// 34 个符号：0-9、A-H、J-N、P-Z（去掉 I 与 O）。协议按符号表下标当基数（34 进制）。
const QString &alphabet() {
    static const QString letters = QStringLiteral("0123456789ABCDEFGHJKLMNPQRSTUVWXYZ");
    return letters;
}

constexpr int kSymbolCount = 16;
constexpr int kGroupSize = 4;

/// 16 个符号按小端序拼成的大整数对 7 取模；基数 = 符号表大小（34）。
int littleEndianMod7(const QString &symbols) {
    const int base = alphabet().size();
    int result = 0;
    int factor = 1;  // base^i mod 7
    for (const QChar ch : symbols) {
        const int value = alphabet().indexOf(ch);
        result = (result + value * factor) % 7;
        factor = (factor * base) % 7;
    }
    return result;
}

QString group(const QString &symbols) {
    QString grouped;
    for (int i = 0; i < symbols.size(); ++i) {
        if (i > 0 && i % kGroupSize == 0) grouped += QLatin1Char('-');
        grouped += symbols.at(i);
    }
    return grouped;
}

}  // namespace

QString ScaffoldingCode::normalize(const QString &code) {
    QString normalized = code.trimmed().toUpper();
    normalized.remove(QLatin1Char(' '));
    if (normalized.startsWith(QStringLiteral("U/"))) normalized.remove(0, 2);
    normalized.remove(QLatin1Char('-'));
    if (normalized.isEmpty()) return {};
    return QStringLiteral("U/") + group(normalized);
}

QString ScaffoldingCode::generate(QString *problem) {
    if (problem) problem->clear();
    auto *generator = QRandomGenerator::system();
    QString symbols;
    symbols.reserve(kSymbolCount);
    // 先取前 15 个随机符号，最后一位由整除约束反解：34 对 7 取模是 6，34^15 ≡ -1（15 为奇数），
    // 于是末位取值就是前 15 位的余数（0..6），唯一确定。
    const int base = alphabet().size();
    for (int i = 0; i < kSymbolCount - 1; ++i) {
        symbols += alphabet().at(generator->bounded(base));
    }
    int prefix = 0;
    int factor = 1;
    for (const QChar ch : symbols) {
        prefix = (prefix + alphabet().indexOf(ch) * factor) % 7;
        factor = (factor * base) % 7;
    }
    const int last = prefix % 7;  // 0..6，都是合法符号
    symbols += alphabet().at(last);
    if (littleEndianMod7(symbols) != 0) {
        if (problem) *problem = QCoreApplication::translate("Network", "房间码生成失败");
        return {};
    }
    return QStringLiteral("U/") + group(symbols);
}

bool ScaffoldingCode::validate(const QString &code, QString *problem) {
    if (problem) problem->clear();
    const QString normalized = normalize(code);
    if (!normalized.startsWith(QStringLiteral("U/"))) {
        if (problem) *problem = QCoreApplication::translate("Network", "邀请码应以 U/ 开头");
        return false;
    }
    const QString symbols = normalized.mid(2).remove(QLatin1Char('-'));
    if (symbols.size() != kSymbolCount) {
        if (problem) *problem = QCoreApplication::translate("Network", "邀请码长度不正确");
        return false;
    }
    for (const QChar ch : symbols) {
        if (!alphabet().contains(ch)) {
            if (problem) *problem = QCoreApplication::translate("Network", "邀请码包含无效字符");
            return false;
        }
    }
    if (littleEndianMod7(symbols) != 0) {
        if (problem) *problem = QCoreApplication::translate("Network", "邀请码校验未通过");
        return false;
    }
    return true;
}

ScaffoldingRoom ScaffoldingCode::parse(const QString &code, QString *problem) {
    if (!validate(code, problem)) return {};
    const QString normalized = normalize(code);
    const QString symbols = normalized.mid(2).remove(QLatin1Char('-'));
    ScaffoldingRoom room;
    room.code = normalized;
    room.networkName = QStringLiteral("scaffolding-mc-") + group(symbols.left(8));
    room.networkSecret = group(symbols.mid(8));
    return room;
}

QString ScaffoldingCode::centerHostname(quint16 port) {
    return QStringLiteral("scaffolding-mc-server-") + QString::number(port);
}

bool ScaffoldingCode::centerPortFromHostname(const QString &hostname, quint16 *port) {
    static const QRegularExpression pattern(QStringLiteral("^scaffolding-mc-server-(\\d{1,5})$"));
    const auto match = pattern.match(hostname.trimmed());
    if (!match.hasMatch()) return false;
    bool ok = false;
    const int value = match.captured(1).toInt(&ok);
    if (!ok || value <= 1024 || value > 65535) return false;
    if (port) *port = static_cast<quint16>(value);
    return true;
}

}  // namespace Network
