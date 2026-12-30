#include "MicrosoftLoginPrompt.hpp"

#include <QClipboard>
#include <QDesktopServices>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QLabel>
#include <QLayout>
#include <QPushButton>
#include <QTimer>
#ifdef Q_OS_LINUX
#include <QProcess>
#include <QStandardPaths>
#include <QSysInfo>
#endif
#include <QVBoxLayout>

#include "InlineMessage.hpp"
#include "OverlayHost.hpp"
#include "TaskProgressBar.hpp"
#include "Theme.hpp"

namespace {
enum Button { Open = 0, Copy = 1, Cancel = 2 };
}

MicrosoftLoginPrompt::MicrosoftLoginPrompt(QObject *parent) : QObject(parent) {}

MicrosoftLoginPrompt::~MicrosoftLoginPrompt() { close(); }

bool MicrosoftLoginPrompt::isOpen() const { return m_box != nullptr; }
InlineMessageBox *MicrosoftLoginPrompt::box() const { return m_box; }
QLabel *MicrosoftLoginPrompt::codeLabel() const { return m_code; }
QLabel *MicrosoftLoginPrompt::statusLabel() const { return m_status; }

bool MicrosoftLoginPrompt::show(OverlayHost *host, const QString &userCode, const QUrl &verificationUri) {
    if (!isOpen()) {
        if (host == nullptr) return false;
        const QString description = tr("登录网页将自动打开，请在网页中输入以下代码（已复制到剪贴板）。");
        auto *box = new InlineMessageBox(
            MessageKind::Information, titleText(), description,
            {openText(), copyText(), cancelText()}, Open, -1);
        // 这三颗都不收卡片（只有取消收），把基类「点了就 accept」那条摘掉，换成自己的。
        for (int i = Open; i <= Cancel; ++i) QObject::disconnect(box->buttonAt(i), &QPushButton::clicked, box, nullptr);
        connect(box->buttonAt(Open), &QPushButton::clicked, this, [this] {
            if (!m_failed) {
                openPage();
                return;
            }
            setFailed(false);
            // 新代码到之前旧的那组已作废，先别让人去开 / 去复制。
            m_box->buttonAt(Open)->setEnabled(false);
            m_box->buttonAt(Copy)->setEnabled(false);
            emit retryRequested();
        });
        connect(box->buttonAt(Copy), &QPushButton::clicked, this, [this] {
            copyCode();
            QPushButton *button = m_box->buttonAt(Copy);
            button->setText(copiedText());
            QTimer::singleShot(1500, button, [button] {
                if (button->text() == copiedText()) button->setText(copyText());
            });
        });
        connect(box->buttonAt(Cancel), &QPushButton::clicked, this, &MicrosoftLoginPrompt::dismiss);

        auto *content = new QWidget(box);
        auto *layout = new QVBoxLayout(content);
        layout->setContentsMargins(0, 4, 0, 0);
        layout->setSpacing(10);
        auto *code = new QLabel(content);
        code->setObjectName(QStringLiteral("microsoftLoginCode"));
        QFont codeFont(QStringLiteral("Cascadia Mono"));  // 同设置页 JVM 参数框；系统等宽在 Windows 上是带衬线的 Courier New
        codeFont.setStyleHint(QFont::Monospace);
        codeFont.setPixelSize(30);
        codeFont.setWeight(QFont::DemiBold);
        codeFont.setLetterSpacing(QFont::AbsoluteSpacing, 6);
        code->setFont(codeFont);
        code->setAlignment(Qt::AlignCenter);
        code->setTextInteractionFlags(Qt::TextSelectableByMouse);
        auto *alternative = new QLabel(content);
        alternative->setObjectName(QStringLiteral("microsoftLoginAlternative"));
        alternative->setWordWrap(true);
        alternative->setTextInteractionFlags(Qt::TextSelectableByMouse);
        // 次说明和 InlineMessageBox::setNote() 那行同一档：小一号、浅一档（先 setFont 再取调色板）。
        alternative->setFont(Theme::textFont(alternative->font(), Theme::TextRole::Caption));
        QPalette altPalette = alternative->palette();
        altPalette.setColor(QPalette::WindowText, altPalette.color(QPalette::PlaceholderText));
        alternative->setPalette(altPalette);
        auto *status = new QLabel(content);
        status->setObjectName(QStringLiteral("microsoftLoginStatus"));
        status->setWordWrap(true);
        status->setTextInteractionFlags(Qt::TextSelectableByMouse);
        auto *progress = new TaskProgressBar(content);
        progress->setRange(0, 0);  // 等多久说不清：来回滚的那一档
        progress->setFixedHeight(4);  // 同任务中心小窗那根细条，粗了像输入框
        layout->addWidget(code);
        layout->addWidget(alternative);
        layout->addWidget(status);
        layout->addWidget(progress);
        box->setContent(content);
        // 卡片宽到两句说明各占一行（量实际字宽，英文同样量）；OverlayHost 再按可用宽度夹住，放不下照常换行。
        const QLabel *body = box->findChild<QLabel *>(InlineMessageBox::textLabelName());
        const int textWidth = qMax(QFontMetrics(body != nullptr ? body->font() : box->font()).horizontalAdvance(description),
                                   QFontMetrics(alternative->font()).horizontalAdvance(alternativeText(verificationUri)));
        const int cardWidth = textWidth + 8 + 2 * OverlayHost::promptPadding() + 2 * OverlayHost::promptFrameWidth();
        box->setResponsiveSize(0.01, 0.0, cardWidth, cardWidth, 0, 0);

        // 摆上去：照 OverlayHost::execEmbedded() 前两步（先摘掉窗口身份，再塞进提示卡），不等它。
        box->hide();
        QWidget *area = host->openPrompt(false);
        if (area == nullptr || area->layout() == nullptr) {
            delete box;
            return false;
        }
        box->setParent(area, Qt::Widget);
        area->layout()->addWidget(box);
        box->setVisible(true);
        m_host = host;
        m_box = box;
        m_code = code;
        m_status = status;
        m_alternative = alternative;
        m_progress = progress;
        // Esc：卡片有焦点时 QDialog 自己 reject（→ finished），焦点在别处时覆盖层发 promptDismissed。
        connect(box, &QDialog::finished, this, &MicrosoftLoginPrompt::dismiss);
        connect(host, &OverlayHost::promptDismissed, box, [this] { dismiss(); });
    }
    m_uri = verificationUri;
    m_code->setText(userCode);
    m_alternative->setText(alternativeText(verificationUri));
    m_box->buttonAt(Open)->setEnabled(true);
    m_box->buttonAt(Copy)->setEnabled(true);
    setFailed(false);
    // 说明里写着「已复制」，所以一摆出来就复制；网页晚一点开，让人先看一眼代码（PCL 是 2 秒）。
    copyCode();
    const int generation = ++m_generation;
    QTimer::singleShot(autoOpenDelayMs(), this, [this, generation] {
        if (generation == m_generation && isOpen() && !m_failed) openPage();
    });
    return true;
}

void MicrosoftLoginPrompt::showFailure(const QString &reason) {
    if (!isOpen()) return;
    ++m_generation;
    setFailed(true);
    m_status->setText(reason);
    m_box->buttonAt(Open)->setEnabled(true);
}

void MicrosoftLoginPrompt::setFailed(bool failed) {
    m_failed = failed;
    m_box->buttonAt(Open)->setText(failed ? retryText() : openText());
    m_box->buttonAt(Copy)->setVisible(!failed);
    m_progress->setVisible(!failed);
    m_status->setText(waitingText());
    QPalette palette = m_alternative->palette();
    palette.setColor(QPalette::WindowText,
                     failed ? Theme::dangerColor(palette) : m_box->palette().color(QPalette::WindowText));
    m_status->setPalette(palette);
    // 失败了代码就作废：调暗到占位字那一档，别让人以为还能用。
    QPalette codePalette = m_code->palette();
    codePalette.setColor(QPalette::WindowText, failed ? m_box->palette().color(QPalette::PlaceholderText)
                                                      : m_box->palette().color(QPalette::WindowText));
    m_code->setPalette(codePalette);
}

QString MicrosoftLoginPrompt::alternativeText(const QUrl &uri) {
    return tr("也可以在其他设备上打开 %1 并输入此代码。").arg(uri.toString());
}

bool MicrosoftLoginPrompt::openVerificationPage(const QUrl &uri) {
#ifdef Q_OS_LINUX
    if (uri.isValid() && uri.scheme() == QStringLiteral("https") && !uri.host().isEmpty() &&
        QGuiApplication::platformName() != QStringLiteral("offscreen") &&
        QSysInfo::kernelVersion().contains(QLatin1String("microsoft"), Qt::CaseInsensitive)) {
        // WSLg 可借 Windows 的默认浏览器打开验证页。参数直接传给进程，避免 shell 解释网址。
        const QString opener = QStandardPaths::findExecutable(QStringLiteral("rundll32.exe"));
        if (!opener.isEmpty() && QProcess::startDetached(opener,
                {QStringLiteral("url.dll,FileProtocolHandler"), uri.toString(QUrl::FullyEncoded)})) {
            return true;
        }
    }
#endif
    return QDesktopServices::openUrl(uri);
}

void MicrosoftLoginPrompt::openPage() {
    if (!openVerificationPage(m_uri) && !m_failed) {
        // 打不开也不停登录：代码和网址都在卡片上，换台设备照样能登。
        m_status->setText(tr("无法打开默认浏览器。"));
    }
}

void MicrosoftLoginPrompt::copyCode() {
    QGuiApplication::clipboard()->setText(m_code->text());
}

void MicrosoftLoginPrompt::dismiss() {
    if (!isOpen()) return;
    close();
    emit cancelled();
}

void MicrosoftLoginPrompt::close() {
    if (!isOpen()) return;
    ++m_generation;
    InlineMessageBox *box = m_box;
    m_box = nullptr;  // 先断开：收卡片这一下里再来的 finished / promptDismissed 都不算取消
    // 看卡片所在的那块区域而不是卡片本身：Esc 走 QDialog::reject() 时卡片已先藏起；被别的提示挤走时它停在不可见的停放区。
    QWidget *area = box->parentWidget();
    if (m_host != nullptr && m_host->promptOpen() && area != nullptr && area->isVisibleTo(m_host))
        m_host->closeOverlay();
    box->deleteLater();
}
