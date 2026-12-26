/**
 * @file AgentComposer.cpp
 * @brief 输入框的键盘边界与附件采集入口（见 .hpp）。
 */

#include "AgentComposer.hpp"

#include "Theme.hpp"

#include <QDir>
#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDropEvent>
#include <QFontMetrics>
#include <QImage>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QMimeData>
#include <QPainter>
#include <QPen>
#include <QRegularExpression>
#include <QUrl>

namespace {

constexpr int kPasteAttachmentChars = 2000;

/// 剪贴板 HTML 里的图：`src` 引号内、裸写都认，大小写不敏感。
QRegularExpression imgSrcPattern() {
    static const QRegularExpression pattern(
        QStringLiteral("<img\\b[^>]*?\\bsrc\\s*=\\s*(?:\"([^\"]*)\"|'([^']*)'|([^\\s>]+))"),
        QRegularExpression::CaseInsensitiveOption);
    return pattern;
}

/// HTML 里那些图的去向：`data:` 解进内存，本地文件只收路径（输入框不读盘），其余（网页上的
/// 远程图）读不到，计数交给调用方决定要不要提示。
struct HtmlImages {
    QList<QImage> images;
    QStringList paths;
    int unreadable = 0;
};

QString unescapeHtmlAttr(QString value) {
    value.replace(QLatin1String("&quot;"), QLatin1String("\""));
    value.replace(QLatin1String("&#39;"), QLatin1String("'"));
    value.replace(QLatin1String("&apos;"), QLatin1String("'"));
    value.replace(QLatin1String("&lt;"), QLatin1String("<"));
    value.replace(QLatin1String("&gt;"), QLatin1String(">"));
    value.replace(QLatin1String("&amp;"), QLatin1String("&"));
    return value;
}

QString localFileFromHtmlSrc(const QString &raw) {
    const QString src = unescapeHtmlAttr(raw.trimmed());
    if (src.isEmpty()) return {};
    if (src.startsWith(QLatin1String("file:"), Qt::CaseInsensitive)) {
        QString normalized = src;
        normalized.replace(QLatin1Char('\\'), QLatin1Char('/'));
        static const QRegularExpression twoSlashDrive(
            QStringLiteral("^file://([A-Za-z]:/.*)$"), QRegularExpression::CaseInsensitiveOption);
        const QRegularExpressionMatch driveMatch = twoSlashDrive.match(normalized);
        if (driveMatch.hasMatch()) {
            normalized = QStringLiteral("file:///") + driveMatch.captured(1);
        }
        const QUrl url(normalized);
        return url.isLocalFile() ? url.toLocalFile() : QString();
    }
    static const QRegularExpression drivePath(QStringLiteral("^[A-Za-z]:[/\\\\]"));
    static const QRegularExpression uncPath(QStringLiteral("^\\\\\\\\[^\\\\]+\\\\[^\\\\]+"));
    if (drivePath.match(src).hasMatch() || uncPath.match(src).hasMatch()) {
        return QDir::fromNativeSeparators(src);
    }
    return {};
}

HtmlImages collectHtmlImages(const QString &html) {
    HtmlImages result;
    const QRegularExpression pattern = imgSrcPattern();
    QRegularExpressionMatchIterator it = pattern.globalMatch(html);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        QString src = match.captured(1);
        if (src.isEmpty()) src = match.captured(2);
        if (src.isEmpty()) src = match.captured(3);
        src = src.trimmed();
        if (src.isEmpty()) continue;
        if (src.startsWith(QLatin1String("data:"), Qt::CaseInsensitive)) {
            const int comma = src.indexOf(QLatin1Char(','));
            const QImage image = comma < 0
                ? QImage()
                : QImage::fromData(QByteArray::fromBase64(src.mid(comma + 1).toLatin1()));
            if (image.isNull()) {
                ++result.unreadable;
                continue;
            }
            result.images.append(image);
            continue;
        }
        const QString path = localFileFromHtmlSrc(src);
        if (path.isEmpty()) {
            ++result.unreadable;
            continue;
        }
        result.paths.append(path);
    }
    return result;
}

}  // namespace

AgentComposer::AgentComposer(QWidget *parent) : QPlainTextEdit(parent) {
    setObjectName(QStringLiteral("agentComposer"));
    setTabChangesFocus(true);
    setPlaceholderText(tr("描述遇到的问题…"));
    setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setAcceptDrops(true);
}

int AgentComposer::minLines() { return 1; }
int AgentComposer::maxLines() { return 8; }
int AgentComposer::pasteAttachmentChars() { return kPasteAttachmentChars; }

QStringList AgentComposer::localFilePaths(const QMimeData *source) {
    if (source == nullptr || !source->hasUrls()) return {};
    QStringList paths;
    for (const QUrl &url : source->urls()) {
        if (!url.isLocalFile()) return {};
        const QString path = url.toLocalFile();
        if (path.isEmpty()) return {};
        paths.append(path);
    }
    return paths;
}

void AgentComposer::keyPressEvent(QKeyEvent *event) {
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        const bool shift = event->modifiers() & Qt::ShiftModifier;
        if (!shift && !m_composing && !(event->modifiers() & Qt::ControlModifier)) {
            emit sendRequested();
            event->accept();
            return;
        }
    }
    QPlainTextEdit::keyPressEvent(event);
}

void AgentComposer::inputMethodEvent(QInputMethodEvent *event) {
    m_composing = !event->commitString().size() && !event->preeditString().isEmpty();
    QPlainTextEdit::inputMethodEvent(event);
}

bool AgentComposer::canInsertFromMimeData(const QMimeData *source) const {
    if (source != nullptr &&
        (source->hasImage() || source->hasHtml() || !localFilePaths(source).isEmpty())) {
        return true;
    }
    return QPlainTextEdit::canInsertFromMimeData(source);
}

void AgentComposer::insertFromMimeData(const QMimeData *source) {
    if (source == nullptr) return;
    const auto emitHtmlImages = [this](const HtmlImages &html) {
        if (html.unreadable > 0) {
            emit noticeRequested(
                tr("剪贴板里有图片来自网页，读不到。请把图片存成文件后拖进来，或用截图工具复制。"));
        }
        if (!html.images.isEmpty()) {
            QList<AgentView::PendingAttachment> attachments;
            for (int i = 0; i < html.images.size(); ++i) {
                AgentView::PendingAttachment attachment;
                attachment.name = html.images.size() > 1
                                      ? QStringLiteral("%1 %2").arg(tr("粘贴的图片")).arg(i + 1)
                                      : tr("粘贴的图片");
                attachment.image = html.images.at(i);
                attachments.append(attachment);
            }
            emit attachmentsProvided(attachments);
        }
        if (!html.paths.isEmpty()) emit filesProvided(html.paths);
    };

    // 判定顺序：多本地文件 → 多图 HTML → 单图位图 → 其余 HTML → 单本地文件 → 过长文本 → 普通文本。
    // 浏览器复制单张网络图时常同时带 CF_DIB 与远程 <img src>，单图位图优先可避免误报读不到。
    const QStringList paths = localFilePaths(source);
    if (paths.size() > 1) {
        emit filesProvided(paths);
        return;
    }
    const bool hasHtml = source->hasHtml();
    const HtmlImages html = hasHtml ? collectHtmlImages(source->html()) : HtmlImages{};
    if (hasHtml && html.images.size() + html.paths.size() > 1) {
        emitHtmlImages(html);
        return;
    }
    if (source->hasImage()) {
        const QImage image = source->imageData().value<QImage>();
        if (!image.isNull()) {
            AgentView::PendingAttachment attachment;
            attachment.name = tr("粘贴的图片");
            attachment.image = image;
            emit attachmentsProvided({attachment});
            return;
        }
    }
    if (hasHtml) {
        if (!html.images.isEmpty() || !html.paths.isEmpty()) {
            emitHtmlImages(html);
            return;
        }
        // 一张都读不到：给提示，文本照旧处理，别把人家一并复制的文字吞掉。
        if (html.unreadable > 0) {
            emit noticeRequested(
                tr("剪贴板里有图片来自网页，读不到。请把图片存成文件后拖进来，或用截图工具复制。"));
        }
    }
    if (!paths.isEmpty()) {
        emit filesProvided(paths);
        return;
    }
    if (source->hasText()) {
        const QString text = source->text();
        // 只带空白的粘贴不往输入框里塞空行（多张图片的剪贴板常带这种纯文本）。
        if (text.trimmed().isEmpty()) return;
        if (text.size() >= kPasteAttachmentChars) {
            AgentView::PendingAttachment attachment;
            attachment.name = QStringLiteral("pasted-text-%1.txt").arg(++m_pastedTextCount);
            attachment.text = text;
            emit attachmentsProvided({attachment});
            return;
        }
    }
    QPlainTextEdit::insertFromMimeData(source);
}

void AgentComposer::dragEnterEvent(QDragEnterEvent *event) {
    if (event == nullptr) return;
    const QMimeData *source = event->mimeData();
    const bool accepted = (source != nullptr && source->hasImage()) || !localFilePaths(source).isEmpty();
    if (accepted) {
        event->acceptProposedAction();
        m_dragActive = true;
        viewport()->update();
        return;
    }
    QPlainTextEdit::dragEnterEvent(event);
}

void AgentComposer::dragLeaveEvent(QDragLeaveEvent *event) {
    m_dragActive = false;
    viewport()->update();
    QPlainTextEdit::dragLeaveEvent(event);
}

void AgentComposer::dropEvent(QDropEvent *event) {
    m_dragActive = false;
    viewport()->update();
    if (event == nullptr) return;
    // 只拦本地文件那一种；文本拖放交给基类（它会走 `insertFromMimeData`）。
    const QStringList paths = localFilePaths(event->mimeData());
    if (!paths.isEmpty()) {
        event->acceptProposedAction();
        emit filesProvided(paths);
        return;
    }
    QPlainTextEdit::dropEvent(event);
}

void AgentComposer::paintEvent(QPaintEvent *event) {
    QPlainTextEdit::paintEvent(event);
    if (!m_dragActive) return;
    QPainter painter(viewport());
    QPen pen(Theme::tokens().primary);
    pen.setWidth(1);
    pen.setStyle(Qt::DashLine);
    painter.setPen(pen);
    const QRect area = viewport()->rect();
    const int y = area.bottom() - 1;
    painter.drawLine(area.left(), y, area.right(), y);
}
