/**
 * @file AgentAttachmentStrip.cpp
 * @brief 待发附件条（见 .hpp）。
 */

#include "AgentAttachmentStrip.hpp"

#include "Theme.hpp"
#include "VersionIcons.hpp"

#include <QCoreApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPushButton>
#include <QScrollArea>

namespace {

constexpr int kTile = 56;
constexpr int kTileGap = 8;

/// 圆角缩略图：按比例裁满 56×56，再套 10 px 的圆角。
QPixmap roundedThumb(const QImage &image) {
    QPixmap pixmap(kTile, kTile);
    pixmap.fill(Qt::transparent);
    if (image.isNull()) return pixmap;
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    QPainterPath path;
    path.addRoundedRect(QRectF(0, 0, kTile, kTile), 10, 10);
    painter.setClipPath(path);
    QImage scaled = image.scaled(kTile, kTile, Qt::KeepAspectRatioByExpanding,
                                 Qt::SmoothTransformation);
    scaled.setDevicePixelRatio(1.0);
    painter.drawImage(QPoint((kTile - scaled.width()) / 2, (kTile - scaled.height()) / 2), scaled);
    return pixmap;
}

/// 文本附件没有缩略图：画一张同尺寸的文件图标卡。图标名要在 `VersionIcons::line()` 的
/// 路径表里（不认识的名字什么都不画，卡片就只剩一块底色）。
QPixmap documentCard(const QColor &fill, const QColor &ink) {
    QPixmap pixmap(kTile, kTile);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    QPainterPath path;
    path.addRoundedRect(QRectF(0, 0, kTile, kTile), 10, 10);
    painter.fillPath(path, fill);
    painter.drawPixmap(QPoint((kTile - 26) / 2, (kTile - 26) / 2),
                       VersionIcons::line(QStringLiteral("process-log"), 26, ink, 1.6));
    return pixmap;
}

QString detailFor(const AgentView::PendingAttachment &attachment) {
    if (!attachment.image.isNull()) {
        return QStringLiteral("%1×%2").arg(attachment.image.width()).arg(attachment.image.height());
    }
    return QCoreApplication::translate("AgentAttachmentStrip", "%1 个字符").arg(attachment.text.size());
}

}  // namespace

AgentAttachmentStrip::AgentAttachmentStrip(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("agentAttachmentStrip"));
    setFixedHeight(72);
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 4, 0, 4);
    layout->setSpacing(0);

    m_scroll = new QScrollArea(this);
    m_scroll->setObjectName(QStringLiteral("agentAttachmentScroll"));
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setWidgetResizable(true);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; }"));
    m_scroll->viewport()->setAutoFillBackground(false);

    m_host = new QWidget(m_scroll);
    m_host->setObjectName(QStringLiteral("agentAttachmentHost"));
    m_host->setAutoFillBackground(false);
    m_row = new QHBoxLayout(m_host);
    m_row->setContentsMargins(0, 0, 0, 0);
    m_row->setSpacing(kTileGap);
    m_row->addStretch(1);
    m_scroll->setWidget(m_host);
    layout->addWidget(m_scroll);

    hide();
}

void AgentAttachmentStrip::setAttachments(const QList<AgentView::PendingAttachment> &attachments) {
    m_attachments = attachments;
    rebuild();
    setVisible(!m_attachments.isEmpty());
}

void AgentAttachmentStrip::rebuild() {
    while (QLayoutItem *item = m_row->takeAt(0)) {
        if (QWidget *widget = item->widget()) {
            widget->hide();
            widget->deleteLater();
        }
        delete item;
    }
    for (int i = 0; i < m_attachments.size(); ++i) {
        const AgentView::PendingAttachment &attachment = m_attachments.at(i);
        auto *tile = new QWidget(m_host);
        tile->setObjectName(QStringLiteral("agentAttachmentTile"));
        tile->setFixedSize(kTile + 4, kTile + 8);
        tile->setToolTip(QStringLiteral("%1\n%2").arg(attachment.name, detailFor(attachment)));

        auto *preview = new QLabel(tile);
        preview->setObjectName(QStringLiteral("agentAttachmentPreview"));
        preview->setFixedSize(kTile, kTile);
        preview->move(0, 8);
        const Theme::Tokens tokens = Theme::tokens();
        if (!attachment.image.isNull()) {
            preview->setPixmap(roundedThumb(attachment.image));
        } else {
            preview->setPixmap(documentCard(tokens.subtle, tokens.secondary));
        }

        auto *remove = new QPushButton(tile);
        remove->setObjectName(QStringLiteral("agentAttachmentRemove"));
        remove->setFixedSize(18, 18);
        remove->move(kTile + 4 - 18, 0);
        remove->setIcon(VersionIcons::line(QStringLiteral("close"), 12, tokens.secondary, 1.8));
        remove->setIconSize(QSize(12, 12));
        remove->setToolTip(QCoreApplication::translate("AgentAttachmentStrip", "移除这个附件"));
        remove->setAccessibleName(remove->toolTip());
        Theme::markButton(remove, Theme::ButtonKind::Ghost);
        const int index = i;
        connect(remove, &QPushButton::clicked, this, [this, index] { emit removeRequested(index); });

        m_row->addWidget(tile);
        tile->show();
    }
    m_row->addStretch(1);
    m_row->activate();
    m_host->updateGeometry();
}
