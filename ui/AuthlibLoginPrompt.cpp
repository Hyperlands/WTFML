/**
 * @file AuthlibLoginPrompt.cpp
 * @brief 第三方认证登录表单的实现（见 .hpp）。
 */

#include "AuthlibLoginPrompt.hpp"

#include <QFontMetrics>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>

#include "InlineMessage.hpp"
#include "OverlayHost.hpp"
#include "Theme.hpp"

namespace {
enum Button { Login = 0, Cancel = 1 };
}

AuthlibLoginPrompt::AuthlibLoginPrompt(QObject *parent) : QObject(parent) {}

AuthlibLoginPrompt::~AuthlibLoginPrompt() { close(); }

bool AuthlibLoginPrompt::isOpen() const { return m_box != nullptr; }

bool AuthlibLoginPrompt::show(OverlayHost *host) {
    if (isOpen()) {
        if (m_server != nullptr) m_server->setFocus();
        return true;
    }
    if (host == nullptr) return false;

    auto *box = new InlineMessageBox(MessageKind::Information, titleText(), descriptionText(),
                                     {loginText(), cancelText()}, Login, -1);
    // 两颗按钮都不收卡片：登录要等请求回来（由调用方 close()），取消由这里收。
    for (int i = Login; i <= Cancel; ++i) {
        QObject::disconnect(box->buttonAt(i), &QPushButton::clicked, box, nullptr);
    }
    connect(box->buttonAt(Login), &QPushButton::clicked, this, &AuthlibLoginPrompt::submit);
    connect(box->buttonAt(Cancel), &QPushButton::clicked, this, &AuthlibLoginPrompt::dismiss);

    auto *content = new QWidget(box);
    auto *layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 4, 0, 0);
    layout->setSpacing(8);
    const auto makeEdit = [content](const QString &objectName, const QString &placeholder) {
        auto *edit = new QLineEdit(content);
        edit->setObjectName(objectName);
        edit->setPlaceholderText(placeholder);
        return edit;
    };
    m_server = makeEdit(AuthlibLoginPrompt::serverEditName(), serverPlaceholderText());
    m_user = makeEdit(AuthlibLoginPrompt::userEditName(), userPlaceholderText());
    m_password = makeEdit(AuthlibLoginPrompt::passwordEditName(), passwordPlaceholderText());
    m_password->setEchoMode(QLineEdit::Password);
    auto *hint = new QLabel(hintText(), content);
    hint->setWordWrap(true);
    hint->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    hint->setFont(Theme::textFont(hint->font(), Theme::TextRole::Caption));
    QPalette hintPalette = hint->palette();
    hintPalette.setColor(QPalette::WindowText, hintPalette.color(QPalette::PlaceholderText));
    hint->setPalette(hintPalette);
    auto *status = new QLabel(content);
    status->setObjectName(statusLabelName());
    status->setWordWrap(true);
    status->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    status->hide();

    layout->addWidget(m_server);
    layout->addWidget(m_user);
    layout->addWidget(m_password);
    layout->addWidget(hint);
    layout->addWidget(status);
    layout->addStretch(1);
    box->setContent(content);

    for (QLineEdit *edit : {m_server, m_user, m_password}) {
        connect(edit, &QLineEdit::returnPressed, this, &AuthlibLoginPrompt::submit);
    }

    // 卡片宽到提示那句各占一行（和 MicrosoftLoginPrompt 同一条算法：量真实字宽，再由
    // OverlayHost 按可用宽度夹住）。
    const QLabel *body = box->findChild<QLabel *>(InlineMessageBox::textLabelName());
    const int textWidth =
        QFontMetrics(body != nullptr ? body->font() : box->font()).horizontalAdvance(descriptionText());
    const int cardWidth = textWidth + 8 + 2 * OverlayHost::promptPadding() + 2 * OverlayHost::promptFrameWidth();
    box->setResponsiveSize(0.01, 0.0, cardWidth, cardWidth, 0, 0);

    box->hide();
    QWidget *area = host->openPrompt(false);
    if (area == nullptr || area->layout() == nullptr) {
        delete box;
        m_server = m_user = m_password = nullptr;
        m_status = nullptr;
        return false;
    }
    box->setParent(area, Qt::Widget);
    area->layout()->addWidget(box);
    box->setVisible(true);
    m_host = host;
    m_box = box;
    m_status = status;
    connect(box, &QDialog::finished, this, &AuthlibLoginPrompt::dismiss);
    connect(host, &OverlayHost::promptDismissed, box, [this] { dismiss(); });
    return true;
}

void AuthlibLoginPrompt::setBusy(bool busy, const QString &what) {
    m_busy = busy;
    if (!isOpen()) return;
    for (QLineEdit *edit : {m_server, m_user, m_password}) {
        if (edit != nullptr) edit->setEnabled(!busy);
    }
    if (QPushButton *button = m_box->buttonAt(Login)) button->setEnabled(!busy);
    if (busy) {
        setStatus(what);
    }
}

void AuthlibLoginPrompt::setStatus(const QString &text) {
    if (!isOpen()) return;
    if (text.isEmpty()) {
        m_status->clear();
        m_status->hide();
        return;
    }
    QPalette palette = m_status->palette();
    palette.setColor(QPalette::WindowText, m_box->palette().color(QPalette::WindowText));
    m_status->setPalette(palette);
    m_status->setText(text);
    m_status->show();
}

void AuthlibLoginPrompt::setConfirmation(const QString &serverName, const QUrl &apiRoot,
                                         bool antiFeaturesEnabled) {
    if (!isOpen()) return;
    setBusy(false);
    if (QPushButton *button = m_box->buttonAt(Login)) button->setText(confirmText());
    // 把最终地址原样摆出来：中间隔了几次跳转、跳到了哪台机器，用户在这一步看清楚。
    QString status = tr("服务器：%1\n%2\n确认无误后再点一次「%3」。")
                         .arg(serverName, apiRoot.toString(), confirmText());
    if (!antiFeaturesEnabled) {
        status += QStringLiteral("\n") +
                  tr("该服务器未声明 Mojang 反特性检查。继续登录会让 authlib-injector 接管部分 Mojang 权限查询，"
                     "请只在你信任该服务器时继续。");
    }
    setStatus(status);
}

void AuthlibLoginPrompt::setError(const QString &reason) {
    if (!isOpen()) return;
    setBusy(false);
    if (reason.isEmpty()) {
        setStatus({});
        return;
    }
    QPalette palette = m_status->palette();
    palette.setColor(QPalette::WindowText, Theme::dangerColor(palette));
    m_status->setPalette(palette);
    m_status->setText(reason);
    m_status->show();
}

void AuthlibLoginPrompt::submit() {
    if (!isOpen() || m_busy) return;
    const QString server = m_server->text().trimmed();
    const QString user = m_user->text().trimmed();
    const QString password = m_password->text();
    // 三格都填了才发出去：空密码交给服务器回一句 403 只是多等一次网络。
    if (server.isEmpty()) {
        setError(tr("请填写认证服务器地址。"));
        m_server->setFocus();
        return;
    }
    if (user.isEmpty()) {
        setError(tr("请填写用户名或邮箱。"));
        m_user->setFocus();
        return;
    }
    if (password.isEmpty()) {
        setError(tr("请填写密码。"));
        m_password->setFocus();
        return;
    }
    setStatus({});
    emit submitted(server, user, password);
}

void AuthlibLoginPrompt::dismiss() {
    if (!isOpen()) return;
    close();
    emit cancelled();
}

void AuthlibLoginPrompt::close() {
    if (!isOpen()) return;
    InlineMessageBox *box = m_box;
    m_box = nullptr;  // 先断开：收卡片这一下里再来的 finished / promptDismissed 都不算取消
    m_server = nullptr;
    m_user = nullptr;
    m_password = nullptr;
    m_status = nullptr;
    m_busy = false;
    // 同 MicrosoftLoginPrompt::close()：看卡片所在的那块区域，不看卡片本身（Esc 时卡片已先藏起）。
    QWidget *area = box->parentWidget();
    if (m_host != nullptr && m_host->promptOpen() && area != nullptr && area->isVisibleTo(m_host)) {
        m_host->closeOverlay();
    }
    box->deleteLater();
}
