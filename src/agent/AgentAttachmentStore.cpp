/**
 * @file AgentAttachmentStore.cpp
 * @brief 附件的编码、落盘与读取（见 .hpp）。
 */

#include "AgentAttachmentStore.hpp"

#include "AgentPaths.hpp"
#include "AgentRedaction.hpp"
#include "AgentSessionCrypto.hpp"

#include <QBuffer>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPainter>
#include <QSaveFile>
#include <QUuid>

#include <algorithm>

namespace {

constexpr int kSourceLongEdgeLimit = 4096;
constexpr qint64 kSourcePixelLimit = 16LL * 1000 * 1000;
constexpr int kEncodeLongEdge = 1568;
constexpr int kJpegQuality = 88;
constexpr int kThumbnailEdge = 96;
constexpr int kMaxThumbnails = 128;
constexpr qint64 kMaxDataUrlBytes = 64LL * 1024 * 1024;
constexpr qint64 kDefaultSessionQuotaBytes = 64 * 1024 * 1024;
constexpr int kMaxAttachments = 8;
constexpr qint64 kMaxImageBytes = 4 * 1024 * 1024;
constexpr qint64 kMaxTextBytes = 256 * 1024;
constexpr qint64 kMaxTotalBytes = 20 * 1024 * 1024;

QString sha256Hex(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QString nameOnly(const QString &fileName) {
    const QString name = QFileInfo(fileName).fileName();
    return name.isEmpty() ? QStringLiteral("attachment") : name;
}

}  // namespace

AgentAttachmentStore::AgentAttachmentStore(const QString &root)
    : m_root(root.isEmpty() ? AgentPaths::attachmentsRootDir() : QDir::cleanPath(root)) {}

void AgentAttachmentStore::setRoot(const QString &root) {
    m_root = root.isEmpty() ? AgentPaths::attachmentsRootDir() : QDir::cleanPath(root);
}

qint64 AgentAttachmentStore::defaultSessionQuotaBytes() { return kDefaultSessionQuotaBytes; }
int AgentAttachmentStore::maxAttachments() { return kMaxAttachments; }
qint64 AgentAttachmentStore::maxImageBytes() { return kMaxImageBytes; }
qint64 AgentAttachmentStore::maxTextBytes() { return kMaxTextBytes; }
qint64 AgentAttachmentStore::maxTotalBytes() { return kMaxTotalBytes; }
int AgentAttachmentStore::encodeLongEdge() { return kEncodeLongEdge; }

QString AgentAttachmentStore::sessionDir(const QString &sessionId) const {
    return m_root + QLatin1Char('/') + sessionId;
}

QString AgentAttachmentStore::pathFor(const QString &sessionId, const QString &attachmentId) const {
    return sessionDir(sessionId) + QLatin1Char('/') + attachmentId + QStringLiteral(".img");
}

qint64 AgentAttachmentStore::sessionBytes(const QString &sessionId) const {
    const QDir dir(sessionDir(sessionId));
    if (!dir.exists()) return 0;
    qint64 total = 0;
    const QFileInfoList files = dir.entryInfoList({QStringLiteral("*.img")}, QDir::Files);
    for (const QFileInfo &info : files) total += std::max<qint64>(0, info.size());
    return total;
}

bool AgentAttachmentStore::checkSourceSize(const QSize &size, QString *problem) {
    if (size.width() <= 0 || size.height() <= 0) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentAttachmentStore", "无法读取这张图片");
        }
        return false;
    }
    const int longEdge = qMax(size.width(), size.height());
    if (longEdge > kSourceLongEdgeLimit) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentAttachmentStore", "原图 %1×%2 超过 %3 像素长边上限")
                           .arg(size.width())
                           .arg(size.height())
                           .arg(kSourceLongEdgeLimit);
        }
        return false;
    }
    if (qint64(size.width()) * qint64(size.height()) > kSourcePixelLimit) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentAttachmentStore", "原图 %1×%2 超过 %3 百万像素上限")
                           .arg(size.width())
                           .arg(size.height())
                           .arg(kSourcePixelLimit / 1000000);
        }
        return false;
    }
    return true;
}

void AgentAttachmentStore::encodeImage(const QImage &image, const QString &fileName,
                                       EncodedAttachment *out) {
    if (out == nullptr) return;
    *out = {};
    out->fileName = nameOnly(fileName);
    if (image.isNull()) {
        out->problem = QCoreApplication::translate("AgentAttachmentStore", "无法读取这张图片");
        return;
    }
    QString problem;
    if (!checkSourceSize(image.size(), &problem)) {
        out->problem = problem;
        return;
    }

    QImage work = image;
    const int longEdge = qMax(work.width(), work.height());
    if (longEdge > kEncodeLongEdge) {
        const double scale = double(kEncodeLongEdge) / double(longEdge);
        const int width = qMax(1, int(work.width() * scale));
        const int height = qMax(1, int(work.height() * scale));
        work = work.scaled(width, height, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }

    // 重编码前先拷进一张干净的画布：QImage 会带着原图的文本块与色彩空间，
    // 存回去就把 EXIF / GPS / 设备信息原样写回盘上了。
    const bool alpha = work.hasAlphaChannel();
    QImage clean(work.size(), alpha ? QImage::Format_ARGB32 : QImage::Format_RGB32);
    clean.fill(alpha ? QColor(Qt::transparent) : QColor(Qt::white));
    {
        QPainter painter(&clean);
        painter.drawImage(0, 0, work);
    }

    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    const char *format = alpha ? "PNG" : "JPEG";
    if (!clean.save(&buffer, format, alpha ? -1 : kJpegQuality)) {
        out->problem = QCoreApplication::translate("AgentAttachmentStore", "无法读取这张图片");
        return;
    }
    buffer.close();

    out->mimeType = alpha ? QStringLiteral("image/png") : QStringLiteral("image/jpeg");
    out->bytes = bytes;
    out->width = clean.width();
    out->height = clean.height();
}

void AgentAttachmentStore::encodeText(const QString &text, const QString &fileName,
                                      EncodedAttachment *out) {
    if (out == nullptr) return;
    *out = {};
    out->fileName = nameOnly(fileName);
    out->mimeType = QStringLiteral("text/plain");
    const AgentRedaction::Result redacted = AgentRedaction::redact(text);
    out->redactedKinds = redacted.kinds;
    if (redacted.text.trimmed().isEmpty()) {
        out->problem = QCoreApplication::translate("AgentAttachmentStore", "附件内容只包含凭据，未添加。");
        return;
    }
    out->bytes = redacted.text.toUtf8();
}

bool AgentAttachmentStore::put(const QString &sessionId, bool encrypted,
                               const EncodedAttachment &encoded, Agent::Attachment *out,
                               QString *problem) {
    if (sessionId.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentAttachmentStore", "附件缺少会话 ID。");
        }
        return false;
    }
    if (!encoded.problem.isEmpty()) {
        if (problem != nullptr) *problem = encoded.problem;
        return false;
    }
    if (encoded.bytes.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentAttachmentStore", "附件内容为空，未写入磁盘。");
        }
        return false;
    }

    const QByteArray plain = encoded.bytes;
    QByteArray stored = plain;
    if (encrypted) {
        stored = AgentSessionCrypto::encrypt(plain);
        if (stored.isEmpty()) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentAttachmentStore", "附件加密失败，未写入磁盘。");
            }
            return false;
        }
    }
    if (m_sessionQuotaBytes > 0 && sessionBytes(sessionId) + stored.size() > m_sessionQuotaBytes) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentAttachmentStore", "会话附件已占满 %1 MB")
                           .arg(double(m_sessionQuotaBytes) / (1024.0 * 1024.0), 0, 'f', 1);
        }
        return false;
    }

    const QString dir = sessionDir(sessionId);
    if (!QDir().mkpath(dir)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentAttachmentStore", "无法创建附件目录。");
        }
        return false;
    }
    const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString path = pathFor(sessionId, id);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(stored) != stored.size() || !file.commit()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentAttachmentStore", "附件写入失败。");
        }
        return false;
    }

    if (out != nullptr) {
        out->id = id;
        out->fileName = encoded.fileName;
        out->mimeType = encoded.mimeType;
        out->bytes = plain.size();
        out->width = encoded.width;
        out->height = encoded.height;
        out->sha256 = sha256Hex(plain);
    }
    return true;
}

bool AgentAttachmentStore::read(const QString &sessionId, const Agent::Attachment &attachment,
                                QByteArray *bytes, QString *problem) {
    if (attachment.id.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentAttachmentStore", "无法读取附件：%1").arg(attachment.fileName);
        }
        return false;
    }
    QFile file(pathFor(sessionId, attachment.id));
    if (!file.open(QIODevice::ReadOnly)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentAttachmentStore", "无法读取附件：%1").arg(attachment.fileName);
        }
        return false;
    }
    QByteArray stored = file.readAll();
    // 读时按落盘字节判定，不看会话当前开关：会话后来关掉加密，旧附件照样读得回来。
    if (AgentSessionCrypto::isEncryptedBody(stored)) {
        stored = AgentSessionCrypto::decrypt(stored);
        if (stored.isEmpty()) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentAttachmentStore", "附件解密失败：%1").arg(attachment.fileName);
            }
            return false;
        }
    }
    if (bytes != nullptr) *bytes = stored;
    return true;
}

void AgentAttachmentStore::rememberDataUrl(const QString &key, const QString &url) {
    if (key.isEmpty()) return;
    const qint64 size = url.size();
    if (m_dataUrls.contains(key)) {
        m_dataUrlBytes -= m_dataUrls.value(key).size();
        m_dataUrls.insert(key, url);
        m_dataUrlBytes += size;
        return;
    }
    while (!m_dataUrlOrder.isEmpty() && m_dataUrlBytes + size > kMaxDataUrlBytes) {
        const QString oldest = m_dataUrlOrder.takeFirst();
        m_dataUrlBytes -= m_dataUrls.value(oldest).size();
        m_dataUrls.remove(oldest);
    }
    if (size > kMaxDataUrlBytes) return;  // 单张就超上限：不进缓存，照旧能取到
    m_dataUrls.insert(key, url);
    m_dataUrlOrder.append(key);
    m_dataUrlBytes += size;
}

bool AgentAttachmentStore::dataUrl(const QString &sessionId, const Agent::Attachment &attachment,
                                   QString *url, QString *problem) {
    const auto cached = m_dataUrls.constFind(attachment.sha256);
    if (!attachment.sha256.isEmpty() && cached != m_dataUrls.constEnd()) {
        if (url != nullptr) *url = cached.value();
        return true;
    }
    QByteArray bytes;
    if (!read(sessionId, attachment, &bytes, problem)) return false;
    const QString value = QStringLiteral("data:%1;base64,%2")
                              .arg(attachment.mimeType.isEmpty() ? QStringLiteral("image/png")
                                                                 : attachment.mimeType,
                                   QString::fromLatin1(bytes.toBase64()));
    rememberDataUrl(attachment.sha256, value);
    if (url != nullptr) *url = value;
    return true;
}

bool AgentAttachmentStore::text(const QString &sessionId, const Agent::Attachment &attachment,
                                QString *text, QString *problem) {
    QByteArray bytes;
    if (!read(sessionId, attachment, &bytes, problem)) return false;
    if (text != nullptr) *text = QString::fromUtf8(bytes);
    return true;
}

void AgentAttachmentStore::rememberThumbnail(const QString &key, const QImage &image) {
    if (key.isEmpty()) return;
    if (!m_thumbnails.contains(key)) {
        while (m_thumbnailOrder.size() >= kMaxThumbnails) {
            m_thumbnails.remove(m_thumbnailOrder.takeFirst());
        }
        m_thumbnailOrder.append(key);
    }
    m_thumbnails.insert(key, image);
}

QImage AgentAttachmentStore::thumbnail(const QString &sessionId, const Agent::Attachment &attachment) {
    const auto cached = m_thumbnails.constFind(attachment.sha256);
    if (!attachment.sha256.isEmpty() && cached != m_thumbnails.constEnd()) return cached.value();
    QByteArray bytes;
    QString problem;
    if (!read(sessionId, attachment, &bytes, &problem)) return {};
    QImage image = QImage::fromData(bytes);
    if (image.isNull()) return {};
    const int longEdge = qMax(image.width(), image.height());
    if (longEdge > kThumbnailEdge) {
        const double scale = double(kThumbnailEdge) / double(longEdge);
        image = image.scaled(qMax(1, int(image.width() * scale)),
                             qMax(1, int(image.height() * scale)),
                             Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    rememberThumbnail(attachment.sha256, image);
    return image;
}

void AgentAttachmentStore::clearCaches() {
    m_dataUrls.clear();
    m_dataUrlOrder.clear();
    m_dataUrlBytes = 0;
    m_thumbnails.clear();
    m_thumbnailOrder.clear();
}

bool AgentAttachmentStore::removeSession(const QString &sessionId) {
    QDir dir(sessionDir(sessionId));
    if (!dir.exists()) return true;
    return dir.removeRecursively();
}
