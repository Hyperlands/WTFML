/**
 * @file AgentComposer.hpp
 * @brief 输入框：Enter 发送、Shift+Enter 换行、输入法组合期间 Enter 不发送。
 *
 * #389：粘贴 / 拖入的图片与过长的文本不在输入框里堆字，而是发 `attachmentsProvided()` 交给页面
 * 摆进附件条；拖进来的本地文件只发 `filesProvided()`（路径），输入框自己不读盘。
 *
 * 多张图片的剪贴板在 Windows 上给的是 HTML（浏览器 / Office），`hasImage()` 一张都拿不到：
 * `data:` 内嵌图直接解码成附件，本地临时文件只收路径，网页上的远程图读不到、发 `noticeRequested()`。
 */

#pragma once

#include "AgentViewTypes.hpp"

#include <QPlainTextEdit>
#include <QStringList>

class QDragEnterEvent;
class QDragLeaveEvent;
class QDropEvent;
class QMimeData;
class QPaintEvent;

class AgentComposer : public QPlainTextEdit {
    Q_OBJECT

public:
    explicit AgentComposer(QWidget *parent = nullptr);

    static int minLines();
    static int maxLines();
    /// 粘贴的文本达到这么长就转成文本附件（字符数）。
    static int pasteAttachmentChars();

signals:
    void sendRequested();
    /// 粘贴的图片 / 过长的文本：一个或多个待发附件。
    void attachmentsProvided(const QList<AgentView::PendingAttachment> &attachments);
    /// 拖进来（或粘贴进来）的本地文件路径；输入框不读盘，由控制器走文件选择那一段。
    void filesProvided(const QStringList &paths);
    /// 剪贴板里的图读不到（网页上的远程图）：页面把这句话摆到提示条上。
    void noticeRequested(const QString &text);

protected:
    void keyPressEvent(QKeyEvent *event) override;
    void inputMethodEvent(QInputMethodEvent *event) override;
    bool canInsertFromMimeData(const QMimeData *source) const override;
    void insertFromMimeData(const QMimeData *source) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragLeaveEvent(QDragLeaveEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void paintEvent(QPaintEvent *event) override;

private:
    /// @p source 里的本地文件路径（全是本地文件时才有值，空表 = 不是）。
    static QStringList localFilePaths(const QMimeData *source);

    bool m_composing = false;
    /// 拖到输入框上时底边画 1 px 虚线；`dragLeaveEvent` 收掉，漏了它虚线会留在输入框上。
    bool m_dragActive = false;
    /// 同一次输入框生命周期内递增：`pasted-text-1.txt`、`pasted-text-2.txt`……
    int m_pastedTextCount = 0;
};
