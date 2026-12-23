/**
 * @file AuthlibLoginPrompt.hpp
 * @brief 第三方认证登录那一张表单（服务器地址 / 用户名 / 密码），摆成一张提示卡。
 *
 * 和 `MicrosoftLoginPrompt` 同一套做法：卡片就是一张 `InlineMessageBox`，**不等它** ——
 * 登录是同步请求（见 `AuthlibClient`），收尾由调用方 `close()`；这里只负责收集输入、
 * 在忙的时候锁住控件、把失败原因写在卡片里。
 *
 * 为什么不是一扇新对话框：它只有三格输入 + 两颗按钮，用现成的提示卡就不必再登记一份
 * 表面、也不必再抄一遍卡片宽度 / Esc / 回车那几条规矩（`AccountSkinDialog` 那边也是
 * 同一句理由）。
 *
 * 这一层不碰业务：密码原样交给信号，落不落盘、发给谁，全在 `MainWindow` / `AuthManager`。
 */

#pragma once

#include <QObject>
#include <QString>
#include <QUrl>

class InlineMessageBox;
class OverlayHost;
class QLabel;
class QLineEdit;
class QPushButton;

class AuthlibLoginPrompt : public QObject {
    Q_OBJECT

public:
    explicit AuthlibLoginPrompt(QObject *parent = nullptr);
    ~AuthlibLoginPrompt() override;

    /// 摆出表单（已经开着就只是把焦点放回第一格）。
    bool show(OverlayHost *host);
    /// 收起表单。不发 `cancelled()`。
    void close();
    bool isOpen() const;
    bool isBusy() const { return m_busy; }

    /// 请求在走：输入框灰掉、「登录」那颗灰掉、状态行写一句「正在连接…」。
    void setBusy(bool busy, const QString &what = QString());
    /// 失败原因写在状态行（危险色）。空串 = 只留下一步的提示。
    void setError(const QString &reason);
    /// 成功之前给用户看的一句进展（例如「正在校验服务器…」）。
    void setStatus(const QString &text);
    /// 服务器解析完了：把最终地址摆出来，并把主按钮换成「确认登录」——
    /// 用户点第二下才发密码（地址能跳，密码不能跟着跳，见 MainWindow 那一段）。
    void setConfirmation(const QString &serverName, const QUrl &apiRoot,
                         bool antiFeaturesEnabled = true);

    /// 卡片本体与三格输入，给验证工程认。没开着时为 nullptr。
    InlineMessageBox *box() const { return m_box; }
    QLineEdit *serverEdit() const { return m_server; }
    QLineEdit *userEdit() const { return m_user; }
    QLineEdit *passwordEdit() const { return m_password; }
    QLabel *statusLabel() const { return m_status; }

    static QString titleText() { return tr("第三方认证登录"); }
    static QString descriptionText() {
        return tr("在这台协议为 Yggdrasil 的认证服务器上登录。密码只用于这一次请求，不会保存在本机，"
                  "只会发给这台认证服务器。");
    }
    static QString serverPlaceholderText() { return tr("认证服务器地址，例如 https://littleskin.cn"); }
    static QString userPlaceholderText() { return tr("用户名或邮箱"); }
    static QString passwordPlaceholderText() { return tr("密码"); }
    static QString hintText() {
        return tr("支持 Yggdrasil / authlib-injector 认证服务器。未声明 Mojang 反特性检查的服务器会在确认时提示风险；"
                  "第三方账号不能用于正版验证服务器或 Realms。");
    }
    static QString serverEditName() { return QStringLiteral("authlibServerEdit"); }
    static QString userEditName() { return QStringLiteral("authlibUserEdit"); }
    static QString passwordEditName() { return QStringLiteral("authlibPasswordEdit"); }
    static QString statusLabelName() { return QStringLiteral("authlibStatus"); }
    static QString loginText() { return tr("登录"); }
    static QString confirmText() { return tr("确认登录"); }
    static QString cancelText() { return tr("取消"); }

signals:
    /// 用户点了「登录」（或在某一格里按了回车）。
    void submitted(const QString &server, const QString &username, const QString &password);
    /// 用户取消 / 按 Esc / 点了卡片外面。表单已经收起。
    void cancelled();

private slots:
    void submit();

private:
    void dismiss();

    bool m_busy = false;
    OverlayHost *m_host = nullptr;
    InlineMessageBox *m_box = nullptr;
    QLineEdit *m_server = nullptr;
    QLineEdit *m_user = nullptr;
    QLineEdit *m_password = nullptr;
    QLabel *m_status = nullptr;
};
