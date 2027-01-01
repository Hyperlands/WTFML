/**
 * @file VersionMetadata.hpp
 * @brief 客户端下载与服务端检查用清单中的原始地址核对版本 JSON，换源时保留同一份校验依据。
 */
#pragma once

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QStringList>

namespace VersionMetadata {

/// 从**官方**那条版本 json 的地址里取出 sha1。
///
/// 官方那条的形状是 `https://piston-meta.mojang.com/v1/packages/<sha1>/<id>.json`，
/// 也就是从末尾往前找**第一个正好 40 位十六进制的路径段** —— 不写死"倒数第二段"：
/// 末尾段的形状（`1.20.1.json` 还是别的）不值得当成约定。
/// 找不到合适的那一段（镜像自拼的地址、地址形状变了、空串）就返回空串，
/// 调用方按"没有期望值 → 不核 sha1"处理（和下载其它文件时 expectedSha1 为空一个口径）。
inline QString sha1FromVersionUrl(const QString &url) {
    const QStringList segments = url.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (int i = segments.size() - 1; i >= 0; --i) {
        const QString candidate = segments.at(i);
        if (candidate.size() != 40) {
            continue;
        }
        bool looksLikeSha1 = true;
        for (const QChar &ch : candidate) {
            const QChar lower = ch.toLower();
            if (!ch.isDigit() && (lower < QLatin1Char('a') || lower > QLatin1Char('f'))) {
                looksLikeSha1 = false;
                break;
            }
        }
        if (looksLikeSha1) {
            return candidate.toLower();
        }
    }
    return QString();
}

inline QJsonDocument parse(const QByteArray &bytes, const QString &expectedId,
                           const QString &expectedSha1, QString &problem) {
    problem.clear();
    if (!expectedSha1.isEmpty()) {
        const QString actual = QString::fromLatin1(
            QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex());
        if (actual != expectedSha1) {
            problem = QCoreApplication::translate("DownloadManager", "SHA-1 校验失败（预期 %1，实际 %2）")
                          .arg(expectedSha1, actual);
        }
    }
    QJsonParseError parseError;
    const QJsonDocument json = QJsonDocument::fromJson(bytes, &parseError);
    if (problem.isEmpty() && parseError.error != QJsonParseError::NoError) {
        problem = QCoreApplication::translate("DownloadManager", "不是合法的 JSON：%1").arg(parseError.errorString());
    }
    if (problem.isEmpty() && !expectedId.isEmpty()) {
        const QString id = json.object().value(QStringLiteral("id")).toString();
        if (id != expectedId) {
            problem = QCoreApplication::translate("DownloadManager", "其中记录的版本号是「%1」，取的是「%2」")
                          .arg(id.isEmpty() ? QCoreApplication::translate("DownloadManager", "（无此字段）") : id,
                               expectedId);
        }
    }
    return problem.isEmpty() ? json : QJsonDocument{};
}

}  // namespace VersionMetadata
