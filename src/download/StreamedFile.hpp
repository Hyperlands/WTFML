#pragma once

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFileInfo>
#include <QDir>
#include <QSaveFile>
#include <QNetworkReply>
#include <functional>

#include "ZipMagic.hpp"

// 一个回复一个临时文件。校验之前不替换原文件；最多读取 64 KiB，不缓存整份下载。
class StreamedFile {
public:
    StreamedFile(const QString &path, bool overwrite, qint64 expectedSize)
        : file(path), hash(QCryptographicHash::Sha1), allowOverwrite(overwrite),
          expectedBytes(expectedSize) {
        QDir().mkpath(QFileInfo(path).absolutePath());
        file.setDirectWriteFallback(false);
        if (!file.open(QIODevice::WriteOnly)) error = file.errorString();
    }
    /// 收尾不受本轮令牌额度限制，仍须遵守文件或分段的预期长度。
    qint64 drain(QNetworkReply *reply) { return drainUpTo(reply, -1); }

    /// 同上，但**最多读 maxBytes 个字节**（-1 = 不限）。限速泵按这一格"喂"回复。
    ///
    /// （下载限速）：抽成"限量版"之后，`drain()` 仍然是一个字节都不少
    /// 的行为 —— 收尾那一趟（`onDownloadReplyFinished`）必须用它把缓冲里剩下的读完，
    /// 否则大小/SHA1 校验会对着一个少了尾巴的文件判失败。
    qint64 drainUpTo(QNetworkReply *reply, qint64 maxBytes) {
        if (!error.isEmpty()) return 0;
        if (!reply->isReadable()) return 0;
        qint64 taken = 0;
        while (reply->bytesAvailable() > 0) {
            qint64 want = 64 * 1024;
            if (maxBytes >= 0) {
                const qint64 left = maxBytes - taken;
                if (left <= 0) break;
                want = qMin(want, left);
            }
            const QByteArray chunk = reply->read(want);
            if (chunk.isEmpty()) break;
            taken += chunk.size();
            // 限速泵、切回不限速、收尾都在这里写盘。超长的那一块也不能写入临时文件。
            if (expectedBytes > 0 && chunk.size() > expectedBytes - bytes) {
                sizeExceeded = true;
                error = QStringLiteral("Downloaded size does not match the expected size");
                file.cancelWriting();
                break;
            }
            if (prefix.size() < 4) prefix += chunk.left(4 - prefix.size());
            if (file.write(chunk) != chunk.size()) { error = file.errorString(); break; }
            hash.addData(chunk);
            bytes += chunk.size();
        }
        return taken;
    }
    QString finish(const QString &sha1, bool zip) {
        if (!error.isEmpty()) return error;
        if (bytes == 0) return QStringLiteral("Server returned an empty body");
        if (expectedBytes > 0 && bytes != expectedBytes) return QStringLiteral("Downloaded size does not match the expected size");
        if (!sha1.isEmpty() && QString::fromLatin1(hash.result().toHex()).compare(sha1, Qt::CaseInsensitive) != 0)
            return QStringLiteral("SHA1 verification failed");
        if (zip && sha1.isEmpty() && !ZipMagic::looksLikeZipHead(prefix))
            return QStringLiteral("Not a zip archive (expected a jar/zip body)");
        // 和打开、写入失败一样记录本地错误，防止目标变动后还向下一个源重复请求。
        if (!allowOverwrite && (QFileInfo::exists(file.fileName()) || QFileInfo(file.fileName()).isSymLink()))
            error = QCoreApplication::translate("StreamedFile", "目标文件已存在，未覆盖。请更换文件名或确认覆盖。");
        if (error.isEmpty() && commitGuard) error = commitGuard();
        if (error.isEmpty() && !file.commit()) error = file.errorString();
        return error;
    }
    QSaveFile file;
    QCryptographicHash hash;
    qint64 bytes = 0;
    QByteArray prefix;
    QString error;
    bool allowOverwrite;
    const qint64 expectedBytes;  // 非正值表示未知，仍按调用方给出的 SHA-1 或归档格式校验。
    bool sizeExceeded = false;
    std::function<QString()> commitGuard;
};
