/**
 * @file MicrosoftLoginPrompt.hpp
 * @brief 微软设备代码登录那张卡片（#184）：内容区中间的提示卡，摆出代码、自动复制并打开网页。
 *
 * 交互照 PCL 的 `MyMsgLogin`：弹出后约 1.5 秒自动打开验证页（代码弹出时就已复制），等待中显示进度，
 * 成功由调用方收起，失败时在卡片里写原因、主按钮换成「重试」。
 *
 * 卡片就是一张 `InlineMessageBox`（同宽、同样的标题与按钮行），只是**不等它**：登录要靠
 * AuthManager 的信号收尾，而 `deviceCodeReady` 发完之后那一头还要接着排轮询，卡住调用方就排不上。
 * 所以这里照 `OverlayHost::execEmbedded()` 的前两步摆上去，收尾交给 `close()` / 用户的取消。
 */

#pragma once

#include <QObject>
#include <QPointer>
#include <QString>
#include <QUrl>

class InlineMessageBox;
class OverlayHost;
class QLabel;
class QProgressBar;

class MicrosoftLoginPrompt : public QObject {
    Q_OBJECT

public:
    explicit MicrosoftLoginPrompt(QObject *parent = nullptr);
    ~MicrosoftLoginPrompt() override;

    /// 摆出（或在已开着的卡片上换成）这一组代码，并立刻复制到剪贴板、约 1.5 秒后打开验证页。
    /// 覆盖层被别的提示占着时摆不上，返回 false（调用方自己退回只复制、开网页）。
    bool show(OverlayHost *host, const QString &userCode, const QUrl &verificationUri);
    /// 卡片里写失败原因，主按钮换成「重试」。
    void showFailure(const QString &reason);
    /// 收起卡片（登录成功那条路）。不发 `cancelled()`。
    void close();
    bool isOpen() const;

    /// 卡片本体与几块控件，给验证工程认。没开着时为 nullptr。
    InlineMessageBox *box() const;
    QLabel *codeLabel() const;
    QLabel *statusLabel() const;

    static int autoOpenDelayMs() { return 1500; }
    static QString titleText() { return tr("登录 Minecraft"); }
    static QString waitingText() { return tr("正在等待网页登录完成…"); }
    static QString retryText() { return tr("重试"); }
    static QString copiedText() { return tr("已复制"); }
    static QString copyText() { return tr("复制代码"); }
    static QString openText() { return tr("打开网页"); }
    static QString cancelText() { return tr("取消"); }
    static QString alternativeText(const QUrl &uri);
    static bool openVerificationPage(const QUrl &uri);

signals:
    /// 用户点了取消 / 按了 Esc。卡片已收起，调用方去 `cancelLogin()`。
    void cancelled();
    /// 用户在失败态点了「重试」。卡片回到等待态，调用方再开一轮登录。
    void retryRequested();

private:
    void openPage();
    void copyCode();
    void setFailed(bool failed);
    void dismiss();

    QPointer<OverlayHost> m_host;
    QPointer<InlineMessageBox> m_box;
    QPointer<QLabel> m_code;
    QPointer<QLabel> m_status;
    QPointer<QLabel> m_alternative;
    QPointer<QProgressBar> m_progress;
    QUrl m_uri;
    bool m_failed = false;
    int m_generation = 0;  ///< 换代码 / 收起时作废还没到点的自动打开
};
