/**
 * @file UiAgentCheck.cpp
 * @brief 智能体页/设置页的纯 UI 检查（offscreen）：五页导航、双栏几何、空态、消息渲染、
 *        API Key 遮挡、协议适配与隐私说明。
 */

#include "Support.hpp"

#include "AgentMarkdown.hpp"
#include "AgentAttachmentStrip.hpp"
#include "AgentComposer.hpp"
#include "AgentMessageView.hpp"
#include "AgentMcpPage.hpp"
#include <QRegularExpression>
#include "AgentPage.hpp"
#include "AgentProviderCatalog.hpp"
#include "AgentSecretEdit.hpp"
#include "AgentApprovalCard.hpp"
#include "AgentSettingsPage.hpp"
#include "AgentToolCard.hpp"
#include "AgentWebSearchPage.hpp"
#include "Animations.hpp"
#include "agent/AgentProviderAdapters.hpp"
#include "UiLanguage.hpp"
#include "agent/AgentToolDetailText.hpp"
#include "InkProbe.hpp"
#include "SettingsPageParts.hpp"
#include "Theme.hpp"
#include "ToggleSwitch.hpp"

#include <QCheckBox>
#include <QBuffer>
#include <QDir>
#include <QElapsedTimer>
#include <QEnterEvent>
#include <QFontDatabase>
#include <QComboBox>
#include <QDesktopServices>
#include <QGroupBox>
#include <QHoverEvent>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QFormLayout>
#include <QJsonArray>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QSettings>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QTextDocument>
#include <QThread>
#include <QTest>
#include <QToolButton>
#include <QUrl>
#include <QWheelEvent>

namespace {
AgentView::Message messageFor(bool user, const QString &text, AgentView::MessageStatus status) {
    AgentView::Message message;
    message.id = QStringLiteral("m-%1").arg(text.left(4));
    message.user = user;
    message.content = text;
    message.status = status;
    return message;
}

/// `canInsertFromMimeData` / `insertFromMimeData` 是 protected：验证工程经派生类取它，不碰 Qt 私有头。
struct ComposerProbe : AgentComposer {
    using AgentComposer::canInsertFromMimeData;
    using AgentComposer::insertFromMimeData;
};

/// 接管外链：记下要打开的网址，测试里不真的打开浏览器。
class LinkProbe : public QObject {
    Q_OBJECT
public:
    QStringList opened;
public slots:
    void open(const QUrl &url) { opened.append(url.toString()); }
};
}  // namespace

int UiAgentCheck() {
    QTemporaryDir fixture;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, fixture.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, fixture.filePath("system"));
    QCoreApplication::instance()->setProperty("wtfml.testAgentDataDir", fixture.filePath("agent"));

    QMainWindow window;
    MainWindowUI ui(&window);
    window.resize(900, 620);
    window.show();
    QApplication::processEvents();

    QTabWidget *tabs = ui.getTabWidget();
    check(tabs != nullptr && tabs->count() == 7, "智能体 UI：七个选项卡（含工具箱）",
          QString::number(tabs != nullptr ? tabs->count() : -1));
    check(tabs != nullptr && tabs->tabText(5) == QStringLiteral("智能体") &&
              MainWindowUI::agentTabIndex() == 5,
          "智能体 UI：智能体是第六颗（最后）");
    check(tabs != nullptr && tabs->currentIndex() == MainWindowUI::homeTabIndex(),
          "智能体 UI：启动仍停在主页");

    // 106（原则 36 去硬描边）：六个页签里露出来的 QFrame / 滚动区都不带默认那一圈边。
    {
        QStringList framed;
        for (int i = 0; i < tabs->count(); ++i) {
            tabs->setCurrentIndex(i);
            QApplication::processEvents();
            for (QFrame *f : window.findChildren<QFrame *>()) {
                if (f->isVisible() && f->frameShape() != QFrame::NoFrame && f->frameWidth() > 0)
                    framed << QStringLiteral("%1(%2)").arg(f->objectName(), QString::fromLatin1(f->metaObject()->className()));
            }
        }
        framed.removeDuplicates();
        check(framed.isEmpty(), "智能体 UI：各页没有带默认边框的 QFrame / 滚动区", framed.join(QStringLiteral(", ")));
    }

    tabs->setCurrentIndex(MainWindowUI::agentTabIndex());
    QApplication::processEvents();
    AgentPage *page = ui.getAgentPage();
    if (page) {
        QList<AgentView::InstanceOption> entries;
        for (int i = 0; i < 32; ++i)
            entries.append({QString::number(i), QStringLiteral("Client %1").arg(i), {}, false});
        entries.append({QStringLiteral("server:paper"), QStringLiteral("Main server"), QStringLiteral("Paper 1.21.8"), true});
        QString chosen;
        const auto selection = QObject::connect(page, &AgentPage::instanceChosen, page,
                                                [&](const QString &id) { chosen = id; });
        page->showInstanceMenu(entries, QString());
        auto *popup = page->findChild<QWidget *>(QStringLiteral("agentInstanceMenu"));
        auto *search = popup ? popup->findChild<QLineEdit *>(QStringLiteral("agentInstanceSearch")) : nullptr;
        auto *scroll = popup ? popup->findChild<QScrollArea *>() : nullptr;
        QApplication::processEvents();
        check(popup && search && scroll && popup->height() < window.height() &&
                  scroll->verticalScrollBar()->maximum() > 0,
              "智能体实例菜单高度有上限，长列表可以滚动");
        if (search) {
            search->setText(QStringLiteral("paper 1.21.8"));
            const auto *server = popup->findChild<QPushButton *>(QStringLiteral("agentInstanceOption32"));
            const auto *client = popup->findChild<QPushButton *>(QStringLiteral("agentInstanceOption0"));
            check(server && !server->isHidden() && client && client->isHidden(),
                  "智能体实例搜索支持服务端类型与版本");
            QTest::keyClick(search, Qt::Key_Return);
            check(chosen == QStringLiteral("server:paper"), "搜索后回车选择匹配服务端");
        }
        if (popup && chosen.isEmpty()) popup->close();
        QObject::disconnect(selection);
        QApplication::processEvents();
    }
    check(page != nullptr && page->objectName() == MainWindowUI::agentTabName(),
          "智能体 UI：按 objectName 找得到页面");
    QWidget *sidebar = page != nullptr ? page->findChild<QWidget *>(QStringLiteral("agentSidebar"))
                                       : nullptr;
    QWidget *chatArea = page != nullptr ? page->findChild<QWidget *>(QStringLiteral("agentChatArea"))
                                        : nullptr;
    auto *sessionsBtn = page != nullptr
                            ? page->findChild<QPushButton *>(QStringLiteral("agentSessionsButton"))
                            : nullptr;
    const int windowWidth = page != nullptr ? page->window()->width() : 0;
    check(sidebar != nullptr && !sidebar->isVisible() && !page->isSessionDrawerOpen(),
          "智能体 UI：会话抽屉默认收起");
    check(chatArea != nullptr && chatArea->width() == page->width(),
          "智能体 UI：对话区占满整页宽",
          QStringLiteral("chat=%1 page=%2").arg(chatArea != nullptr ? chatArea->width() : -1).arg(page->width()));
    check(sessionsBtn != nullptr && sessionsBtn->toolTip() == QStringLiteral("会话列表") &&
              sessionsBtn->accessibleName() == QStringLiteral("会话列表"),
          "智能体 UI：顶行最左有「会话列表」图标按钮");
    check(sidebar != nullptr &&
              sidebar->width() == (windowWidth < 1024 ? AgentPage::sidebarNarrowWidth() : AgentPage::sidebarWidth()),
          "智能体 UI：抽屉宽按窗口宽取 236 / 216（1024 为界）",
          QStringLiteral("窗口 %1 / 抽屉 %2").arg(windowWidth).arg(sidebar != nullptr ? sidebar->width() : -1));
    // "窄"这一档用一个不在布局里的 AgentPage 单独量：自己就是窗口，宽 700 < 1024 → 216。
    {
        AgentPage narrowPage;
        narrowPage.show();
        QApplication::processEvents();
        narrowPage.resize(700, 500);
        QApplication::processEvents();
        QWidget *narrowSidebar =
            narrowPage.findChild<QWidget *>(QStringLiteral("agentSidebar"));
        check(narrowSidebar != nullptr &&
                  narrowSidebar->width() == AgentPage::sidebarNarrowWidth(),
              "智能体 UI：窄页面抽屉降到 216",
              QStringLiteral("抽屉 %1 / 页面宽 %2")
                  .arg(narrowSidebar != nullptr ? narrowSidebar->width() : -1)
                  .arg(narrowPage.width()));
    }

    const auto find = [page](const char *name) {
        return page != nullptr ? page->findChild<QWidget *>(QString::fromLatin1(name)) : nullptr;
    };
    check(find("agentSessionList") != nullptr && find("agentNewSessionButton") != nullptr &&
              find("agentSessionSearch") != nullptr && find("agentChatHeader") != nullptr &&
              find("agentMoreButton") != nullptr && find("agentInstanceLockChip") != nullptr &&
              find("agentApiSettingsButton") != nullptr &&
              find("agentMessageScroll") != nullptr && find("agentComposer") != nullptr &&
              find("agentSendButton") != nullptr && find("agentStopButton") != nullptr &&
              find("agentApiWarnChip") != nullptr && find("agentEmptyState") != nullptr &&
              find("agentEncryptSessionCheck") != nullptr,
          "智能体 UI：关键 objectName 全在");
    auto *empty = find("agentEmptyState");
    check(empty != nullptr && empty->isVisible(), "智能体 UI：空态可见");
    auto *send = qobject_cast<QPushButton *>(find("agentSendButton"));
    auto *stop = qobject_cast<QPushButton *>(find("agentStopButton"));
    check(send != nullptr && !send->isEnabled(), "智能体 UI：未配置 API 时发送禁用");
    check(stop != nullptr && !stop->isVisible(), "智能体 UI：空闲时停止按钮不露头");
    // 427：未配置时输入岛照常摆着（只读），发送位换成「配置 API」主按钮；空态只留标题和说明。
    auto *composerRow = find("agentComposerRow");
    auto *configure = qobject_cast<QPushButton *>(find("agentConfigureButton"));
    check(composerRow != nullptr && composerRow->isVisible() && page->composer()->isReadOnly() &&
              configure != nullptr && configure->isVisible() && send != nullptr && !send->isVisible(),
          "智能体 UI：未配置 API 时输入岛可见、输入框只读、发送位是「配置 API」");
    {
        int settingsHits = 0;
        const QMetaObject::Connection hit =
            QObject::connect(page, &AgentPage::settingsRequested, page, [&settingsHits] { ++settingsHits; });
        if (configure != nullptr) configure->click();
        QObject::disconnect(hit);
        check(settingsHits == 1, "智能体 UI：点「配置 API」发出 settingsRequested",
              QStringLiteral("次数 %1").arg(settingsHits));
    }
    check(find("agentEmptyConfigureButton") == nullptr, "智能体 UI：空态不再另放一颗「配置 API」");
    // 427：有过对话后 API 失效，空态不出，输入岛和「配置 API」也得还在；胶囊提示写具体原因。
    page->setMessages({messageFor(true, QStringLiteral("启动就崩溃"), AgentView::MessageStatus::Complete)});
    page->setConfigured(false, QStringLiteral("API 未配置（缺少 API Key）"));
    QApplication::processEvents();
    auto *apiWarn = find("agentApiWarnChip");
    check(empty != nullptr && !empty->isVisible() && composerRow != nullptr && composerRow->isVisible() &&
              configure != nullptr && configure->isVisible(),
          "智能体 UI：已有对话且未配置时，输入岛与「配置 API」仍可见");
    check(apiWarn != nullptr && apiWarn->isVisible() && apiWarn->toolTip().contains(QStringLiteral("缺少 API Key")),
          "智能体 UI：「API 未配置」胶囊提示写出具体原因",
          apiWarn != nullptr ? apiWarn->toolTip() : QString());
    page->clearMessages();

    page->setConfigured(true, QStringLiteral("API 已配置"));
    check(composerRow != nullptr && composerRow->isVisible() && !page->composer()->isReadOnly() &&
              configure != nullptr && !configure->isVisible() && send != nullptr && send->isVisible(),
          "智能体 UI：配置好后「配置 API」收起，变回发送钮");
    page->composer()->setPlainText(QStringLiteral("你好"));
    QApplication::processEvents();
    check(send != nullptr && send->isEnabled(), "智能体 UI：配置 + 有文字后发送可用");
    if (send != nullptr && composerRow != nullptr) {
        // 110：发送钮悬停要有一档反馈（圆钮样式表曾盖掉主按钮的控件级悬停色）。离屏得手喂悬停进入 + 移动。
        const auto sample = [&] {
            const QImage row = composerRow->grab().toImage();
            const QPoint at = send->mapTo(composerRow, QPoint(6, 18));  // 圆内、箭头外
            return row.pixelColor((at.toPointF() * row.devicePixelRatio()).toPoint());
        };
        const QColor idle = sample();
        send->setAttribute(Qt::WA_UnderMouse, true);
        const QPointF at(send->rect().center());
        QHoverEvent enter(QEvent::HoverEnter, at, send->mapToGlobal(at), QPointF(-1, -1));
        QApplication::sendEvent(send, &enter);
        QMouseEvent move(QEvent::MouseMove, at, send->mapToGlobal(at), Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(send, &move);
        const QColor hovered = sample();
        send->setAttribute(Qt::WA_UnderMouse, false);
        QHoverEvent leave(QEvent::HoverLeave, at, send->mapToGlobal(at), at);
        QApplication::sendEvent(send, &leave);
        check(hovered != idle, "智能体 UI：发送钮悬停色和常态色不同",
              QStringLiteral("常态 %1 / 悬停 %2").arg(idle.name(), hovered.name()));
    }
    page->setStreaming(true);
    QApplication::processEvents();
    check(stop != nullptr && stop->isVisible() && !send->isVisible(),
          "智能体 UI：流式中停止替代发送");
    if (stop != nullptr && composerRow != nullptr) {
        // 110：停止钮要有自己的圆底（r104 冰川碧湖下底被刷透明，只剩小空心框）。
        // 圆内、方块外一点 vs 钮左外侧一点，颜色必须不同。
        const QImage row = composerRow->grab().toImage();
        const qreal dpr = row.devicePixelRatio();
        const QPoint origin = stop->mapTo(composerRow, QPoint(0, 0));
        const QColor inside = row.pixelColor(((origin + QPoint(6, 18)).toPointF() * dpr).toPoint());
        const QColor outside = row.pixelColor(((origin + QPoint(-4, 18)).toPointF() * dpr).toPoint());
        check(inside != outside, "智能体 UI：生成中停止钮有圆底（和输入岛底色分得开）",
              QStringLiteral("圆内 %1 / 钮外 %2").arg(inside.name(), outside.name()));
    }
    page->setStreaming(false);

    // ---------- #389：粘贴图片 / 长文本、拖入文件、附件条与删除 ----------
    {
        ComposerProbe probe;
        int provided = 0;
        QList<AgentView::PendingAttachment> got;
        QStringList dropped;
        QObject::connect(&probe, &AgentComposer::attachmentsProvided, &probe,
                         [&](const QList<AgentView::PendingAttachment> &list) {
                             provided += list.size();
                             got = list;
                         });
        QObject::connect(&probe, &AgentComposer::filesProvided, &probe,
                         [&](const QStringList &paths) { dropped = paths; });

        QImage pasted(320, 240, QImage::Format_RGB32);
        pasted.fill(QColor(20, 120, 200));
        QMimeData imageMime;
        imageMime.setImageData(pasted);
        check(probe.canInsertFromMimeData(&imageMime),
              "#389 输入框：只含图片的剪贴板允许粘贴");
        probe.insertFromMimeData(&imageMime);
        check(provided == 1 && !got.isEmpty() && !got.constFirst().image.isNull() &&
                  probe.toPlainText().isEmpty(),
              "#389 输入框：粘贴图片变附件，不插文本");

        QMimeData shortText;
        shortText.setText(QString(AgentComposer::pasteAttachmentChars() - 1, QLatin1Char('a')));
        probe.insertFromMimeData(&shortText);
        check(provided == 1 && probe.toPlainText().size() == AgentComposer::pasteAttachmentChars() - 1,
              "#389 输入框：1999 字符照常插入");
        probe.clear();

        QMimeData longText;
        longText.setText(QString(AgentComposer::pasteAttachmentChars(), QLatin1Char('b')));
        probe.insertFromMimeData(&longText);
        check(provided == 2 && probe.toPlainText().isEmpty() &&
                  got.constFirst().name == QStringLiteral("pasted-text-1.txt") &&
                  !got.constFirst().text.isEmpty(),
              "#389 输入框：2000 字符转成文本附件");

        QMimeData fileMime;
        fileMime.setUrls({QUrl::fromLocalFile(QDir::temp().filePath(QStringLiteral("dropped.png")))});
        probe.insertFromMimeData(&fileMime);
        check(dropped.size() == 1 && dropped.constFirst().endsWith(QStringLiteral("dropped.png")) &&
                  probe.toPlainText().isEmpty(),
              "#389 输入框：本地文件只发路径，不读盘");

        // 多张图片的剪贴板给的是 HTML：`hasImage()` 一张都拿不到，图在 <img src> 里。
        int htmlAttachments = 0;
        int htmlImageCount = 0;
        QStringList htmlPaths;
        QStringList htmlNotices;
        QObject::connect(&probe, &AgentComposer::attachmentsProvided, &probe,
                         [&](const QList<AgentView::PendingAttachment> &list) {
                             htmlAttachments += list.size();
                             for (const AgentView::PendingAttachment &item : list) {
                                 if (!item.image.isNull()) ++htmlImageCount;
                             }
                         });
        QObject::connect(&probe, &AgentComposer::filesProvided, &probe,
                         [&](const QStringList &paths) { htmlPaths = paths; });
        QObject::connect(&probe, &AgentComposer::noticeRequested, &probe,
                         [&](const QString &text) { htmlNotices.append(text); });
        const auto resetHtml = [&] {
            htmlAttachments = 0;
            htmlImageCount = 0;
            htmlPaths.clear();
            htmlNotices.clear();
            probe.clear();
        };

        QByteArray pngBytes;
        {
            QBuffer buffer(&pngBytes);
            buffer.open(QIODevice::WriteOnly);
            pasted.save(&buffer, "PNG");
        }
        const QString dataUri =
            QStringLiteral("data:image/png;base64,") + QString::fromLatin1(pngBytes.toBase64());

        resetHtml();
        QMimeData htmlMime;
        htmlMime.setHtml(QStringLiteral("<img src=\"%1\"><img src=\"%2\">").arg(dataUri, dataUri));
        // 多图剪贴板常带一段纯文本：不该再被收成文本附件，也不该插进输入框。
        htmlMime.setText(QString(AgentComposer::pasteAttachmentChars(), QLatin1Char('c')));
        probe.insertFromMimeData(&htmlMime);
        check(htmlAttachments == 2 && htmlImageCount == 2 && htmlPaths.isEmpty() &&
                  htmlNotices.isEmpty() && probe.toPlainText().isEmpty(),
              "#389 输入框：HTML 里两张 data: 图变成两个附件，长文本不再被收成文本附件");

        resetHtml();
        QMimeData localHtml;
        localHtml.setHtml(QStringLiteral("<img width=\"10\" src=\"file:///C:/tmp/a.png\">"
                                         "<img src='file:///C:/tmp/b.png'>"));
        localHtml.setText(QStringLiteral("\r\n"));
        probe.insertFromMimeData(&localHtml);
        check(htmlAttachments == 0 && htmlPaths.size() == 2 &&
                  htmlPaths.constFirst().endsWith(QStringLiteral("a.png")) &&
                  htmlPaths.constLast().endsWith(QStringLiteral("b.png")) &&
                  probe.toPlainText().isEmpty(),
              "#389 输入框：HTML 里的本地图片只发路径，不读盘");

        resetHtml();
        QMimeData remoteHtml;
        remoteHtml.setHtml(QStringLiteral("<img src=\"https://example.com/a.png\">"));
        remoteHtml.setText(QString(AgentComposer::pasteAttachmentChars(), QLatin1Char('d')));
        probe.insertFromMimeData(&remoteHtml);
        check(htmlNotices.size() == 1 && htmlAttachments == 1 && htmlImageCount == 0 &&
                  probe.toPlainText().isEmpty(),
              "#389 输入框：HTML 里只有远程图时给一条提示，文本照旧收成文本附件");

        resetHtml();
        QMimeData mixedHtml;
        mixedHtml.setHtml(
            QStringLiteral("<img src=\"%1\"><img src=\"https://example.com/b.png\">").arg(dataUri));
        probe.insertFromMimeData(&mixedHtml);
        check(htmlAttachments == 1 && htmlImageCount == 1 && htmlNotices.size() == 1 &&
                  probe.toPlainText().isEmpty(),
              "#389 输入框：HTML 里一半读得到一半读不到时，读得到的收下并给提示");

        resetHtml();
        QMimeData blankText;
        blankText.setText(QStringLiteral("\r\n\r\n"));
        probe.insertFromMimeData(&blankText);
        check(htmlAttachments == 0 && htmlNotices.isEmpty() && probe.toPlainText().isEmpty(),
              "#389 输入框：只带空白的文本不插进输入框");

        resetHtml();
        QMimeData winLocalHtml;
        winLocalHtml.setHtml(QStringLiteral(
            "<img src=\"file:///C:\\tmp\\a.png\">"
            "<img src=\"file://C:/tmp/b.png\">"
            "<img src=\"C:\\tmp\\c.png\">"
            "<img src=\"file:///C:/tmp/a&amp;b.png\">"));
        probe.insertFromMimeData(&winLocalHtml);
        // file URL 按本机路径规则解码。Unix 保留根斜杠，裸路径里的反斜杠是普通字符。
#ifdef Q_OS_WIN
        const QStringList expectedPaths{QStringLiteral("C:/tmp/a.png"), QStringLiteral("C:/tmp/b.png"),
                                        QStringLiteral("C:/tmp/c.png"), QStringLiteral("C:/tmp/a&b.png")};
#else
        const QStringList expectedPaths{QStringLiteral("/C:/tmp/a.png"), QStringLiteral("/C:/tmp/b.png"),
                                        QStringLiteral("C:\\tmp\\c.png"), QStringLiteral("/C:/tmp/a&b.png")};
#endif
        check(htmlAttachments == 0 && htmlNotices.isEmpty() && htmlPaths == expectedPaths,
              "#389 输入框：HTML 里的反斜杠、双斜杠盘符、裸路径与 HTML 实体本地图片全部识别",
              htmlPaths.join(QStringLiteral(" | ")));

        resetHtml();
        QMimeData nativeLocalHtml;
        const QString localImage = fixture.filePath(QStringLiteral("a b&c.png"));
        const QString localUrl = QUrl::fromLocalFile(localImage).toString(QUrl::FullyEncoded).toHtmlEscaped();
        nativeLocalHtml.setHtml(QStringLiteral("<img src=\"%1\">").arg(localUrl));
        probe.insertFromMimeData(&nativeLocalHtml);
        check(htmlAttachments == 0 && htmlNotices.isEmpty() && htmlPaths == QStringList{localImage},
              "#389 输入框：HTML 里的本机文件 URL 还原空格和实体字符", htmlPaths.join(QStringLiteral(" | ")));

        resetHtml();
        QMimeData imageAndMultiHtml;
        imageAndMultiHtml.setImageData(pasted);
        imageAndMultiHtml.setHtml(
            QStringLiteral("<img src=\"%1\"><img src=\"%2\">").arg(dataUri, dataUri));
        probe.insertFromMimeData(&imageAndMultiHtml);
        check(htmlAttachments == 2 && htmlImageCount == 2 && htmlNotices.isEmpty() &&
                  probe.toPlainText().isEmpty(),
              "#389 输入框：同时带单张位图与多张 data: HTML 图时收下全部 HTML 图");

        resetHtml();
        QMimeData imageAndMultiFiles;
        imageAndMultiFiles.setImageData(pasted);
        imageAndMultiFiles.setUrls(
            {QUrl::fromLocalFile(QDir::temp().filePath(QStringLiteral("one.png"))),
             QUrl::fromLocalFile(QDir::temp().filePath(QStringLiteral("two.png")))});
        probe.insertFromMimeData(&imageAndMultiFiles);
        check(htmlAttachments == 0 && htmlPaths.size() == 2 &&
                  htmlPaths.constFirst().endsWith(QStringLiteral("one.png")) &&
                  htmlPaths.constLast().endsWith(QStringLiteral("two.png")) &&
                  probe.toPlainText().isEmpty(),
              "#389 输入框：同时带单张位图与多个本地文件时发出全部路径");

        resetHtml();
        QMimeData imageAndRemoteHtml;
        imageAndRemoteHtml.setImageData(pasted);
        imageAndRemoteHtml.setHtml(QStringLiteral("<img src=\"https://example.com/single.png\">"));
        probe.insertFromMimeData(&imageAndRemoteHtml);
        check(htmlAttachments == 1 && htmlImageCount == 1 && htmlNotices.isEmpty() &&
                  probe.toPlainText().isEmpty(),
              "#389 输入框：同时带单张位图与单个远程 HTML 图时收下位图且不误报提示");

        // 页面那一侧：附件条、发送按钮与删除。
        page->composer()->clear();
        page->clearPendingAttachments();
        QApplication::processEvents();
        AgentAttachmentStrip *strip = page->attachmentStrip();
        check(strip != nullptr && !strip->isVisible() && page->pendingAttachments().isEmpty(),
              "#389 附件条：空表时整条收着");

        AgentView::PendingAttachment pending;
        pending.name = QStringLiteral("截图.png");
        pending.image = pasted;
        page->addPendingAttachments({pending});
        QApplication::processEvents();
        check(strip != nullptr && strip->isVisible() && strip->count() == 1 &&
                  page->composer()->toPlainText().isEmpty() && send != nullptr && send->isEnabled(),
              "#389 附件条：只带附件时发送可用");

        auto *remove = page->findChild<QPushButton *>(QStringLiteral("agentAttachmentRemove"));
        if (remove != nullptr) remove->click();
        QApplication::processEvents();
        check(strip != nullptr && !strip->isVisible() && page->pendingAttachments().isEmpty() &&
                  send != nullptr && !send->isEnabled(),
              "#389 附件条：删掉最后一份后条子收起、发送灰");

        // 文本附件的卡片必须画出图标：图标名写错时 `VersionIcons::line()` 什么都不画，卡片只剩一块
        // 底色（看着像空白）。量卡片内圈（避开圆角）的不重复颜色数，只有一色就是没画。
        AgentView::PendingAttachment textPending;
        textPending.name = QStringLiteral("pasted-text-1.txt");
        textPending.text = QString(120, QLatin1Char('x'));
        page->addPendingAttachments({textPending});
        QApplication::processEvents();
        QLabel *card = nullptr;
        if (strip != nullptr) {
            const auto previews = strip->findChildren<QLabel *>(QStringLiteral("agentAttachmentPreview"));
            for (QLabel *candidate : previews) {
                if (candidate->isVisible()) {
                    card = candidate;
                    break;
                }
            }
        }
        int distinctColors = 0;
        if (card != nullptr && !card->pixmap().isNull()) {
            const QImage image = card->pixmap().toImage().convertToFormat(QImage::Format_ARGB32);
            QSet<QRgb> seen;
            for (int y = 12; y < image.height() - 12; ++y) {
                for (int x = 12; x < image.width() - 12; ++x) seen.insert(image.pixel(x, y));
            }
            distinctColors = seen.size();
        }
        check(card != nullptr && distinctColors >= 2, "#389 附件条：文本附件的卡片画出图标",
              QStringLiteral("卡片内圈颜色数 %1").arg(distinctColors));
        page->clearPendingAttachments();
        QApplication::processEvents();

        // 附件条已经可见时再追加第二张图、以及删掉多张里的第一张：`m_host` 不能塌成 0×0 变空白。
        QImage blue(320, 240, QImage::Format_RGB32);
        blue.fill(QColor(20, 120, 200));
        QImage orange(320, 240, QImage::Format_RGB32);
        orange.fill(QColor(220, 120, 20));
        AgentView::PendingAttachment pendingBlue;
        pendingBlue.name = QStringLiteral("blue.png");
        pendingBlue.image = blue;
        AgentView::PendingAttachment pendingOrange;
        pendingOrange.name = QStringLiteral("orange.png");
        pendingOrange.image = orange;

        const auto closeColor = [](const QColor &actual, const QColor &expected) {
            return qAbs(actual.red() - expected.red()) <= 20 &&
                   qAbs(actual.green() - expected.green()) <= 20 &&
                   qAbs(actual.blue() - expected.blue()) <= 20;
        };
        const auto visiblePreviews = [strip] {
            QList<QLabel *> result;
            if (strip == nullptr) return result;
            for (QLabel *label :
                 strip->findChildren<QLabel *>(QStringLiteral("agentAttachmentPreview"))) {
                if (label->isVisible()) result.append(label);
            }
            return result;
        };
        const auto sampleCenter = [strip](QLabel *label) {
            if (strip == nullptr || label == nullptr) return QColor();
            const QImage shot = strip->grab().toImage();
            const QPoint center = label->mapTo(strip, label->rect().center());
            const QPoint px = (center.toPointF() * shot.devicePixelRatio()).toPoint();
            return shot.rect().contains(px) ? shot.pixelColor(px) : QColor();
        };

        page->addPendingAttachments({pendingBlue});
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QApplication::processEvents();
        check(strip != nullptr && strip->isVisible() && strip->count() == 1,
              "#389 附件条：先加入第一张图片后附件条可见");

        page->addPendingAttachments({pendingOrange});
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QApplication::processEvents();
        QWidget *stripHost =
            strip != nullptr ? strip->findChild<QWidget *>(QStringLiteral("agentAttachmentHost"))
                             : nullptr;
        QList<QLabel *> twoPreviews = visiblePreviews();
        const QColor firstSample = twoPreviews.size() >= 1 ? sampleCenter(twoPreviews.at(0)) : QColor();
        const QColor secondSample = twoPreviews.size() >= 2 ? sampleCenter(twoPreviews.at(1)) : QColor();
        check(strip != nullptr && strip->isVisible() && strip->count() == 2 &&
                  stripHost != nullptr && stripHost->width() >= 120 && stripHost->height() >= 64 &&
                  twoPreviews.size() == 2 &&
                  closeColor(firstSample, QColor(20, 120, 200)) &&
                  closeColor(secondSample, QColor(220, 120, 20)),
              "#389 附件条：可见状态下追加第二张图片，宿主不塌缩且两张缩略图都画出来",
              QStringLiteral("host=%1x%2 previews=%3 c1=%4 c2=%5")
                  .arg(stripHost != nullptr ? stripHost->width() : -1)
                  .arg(stripHost != nullptr ? stripHost->height() : -1)
                  .arg(twoPreviews.size())
                  .arg(firstSample.name(), secondSample.name()));

        const auto removeButtons =
            strip != nullptr ? strip->findChildren<QPushButton *>(QStringLiteral("agentAttachmentRemove"))
                             : QList<QPushButton *>{};
        QPushButton *firstRemove = nullptr;
        for (QPushButton *button : removeButtons) {
            if (button->isVisible()) {
                firstRemove = button;
                break;
            }
        }
        if (firstRemove != nullptr) firstRemove->click();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QApplication::processEvents();
        stripHost = strip != nullptr ? strip->findChild<QWidget *>(QStringLiteral("agentAttachmentHost"))
                                     : nullptr;
        QList<QLabel *> onePreview = visiblePreviews();
        const QColor remainingSample =
            onePreview.size() == 1 ? sampleCenter(onePreview.at(0)) : QColor();
        check(strip != nullptr && strip->isVisible() && strip->count() == 1 &&
                  stripHost != nullptr && stripHost->width() >= 60 && stripHost->height() >= 64 &&
                  onePreview.size() == 1 && closeColor(remainingSample, QColor(220, 120, 20)),
              "#389 附件条：删掉第一张后仍剩一张，宿主不塌缩且剩余缩略图可见",
              QStringLiteral("host=%1x%2 previews=%3 c=%4")
                  .arg(stripHost != nullptr ? stripHost->width() : -1)
                  .arg(stripHost != nullptr ? stripHost->height() : -1)
                  .arg(onePreview.size())
                  .arg(remainingSample.name()));

        page->clearPendingAttachments();
        QApplication::processEvents();
    }

    QList<AgentView::SessionMeta> sessions;
    for (int i = 0; i < 2; ++i) {
        AgentView::SessionMeta meta;
        meta.id = QStringLiteral("s%1").arg(i);
        meta.title = QStringLiteral("会话 %1").arg(i);
        meta.updatedAt = QDateTime::currentDateTimeUtc().addSecs(-i * 60);
        meta.pinned = i == 1;
        sessions.append(meta);
    }
    page->setSessions(sessions);
    page->setCurrentSession(QStringLiteral("s0"));
    auto *list = qobject_cast<QListWidget *>(find("agentSessionList"));
    // 固定的那条单独一组排最前，今天的另一组；组名是不可点的小标题行。
    QStringList rows;
    for (int i = 0; list != nullptr && i < list->count(); ++i) rows << list->item(i)->text();
    check(rows == QStringList{QStringLiteral("固定"), QStringLiteral("会话 1"), QStringLiteral("今天"), QStringLiteral("会话 0")},
          "智能体 UI：会话按 固定 / 今天 分组", rows.join(QStringLiteral(" | ")));
    check(list != nullptr && list->count() == 4 && list->item(0)->flags() == Qt::NoItemFlags,
          "智能体 UI：分组小标题不可选");
    check(AgentPage::relativeTime(sessions.at(1).updatedAt, QDateTime::currentDateTimeUtc())
              .contains(QStringLiteral("分钟")),
          "智能体 UI：相对时间");

    // 106：会话就地改名（顶行标题点一下 / 列表双击），回车确认、Esc 取消、空串算取消；不弹窗。
    {
        QStringList renames;
        const QMetaObject::Connection spy = QObject::connect(
            page, &AgentPage::sessionRenameRequested,
            [&renames](const QString &id, const QString &title) { renames << id + QLatin1Char('=') + title; });
        const auto key = [](QWidget *w, int k) {
            QKeyEvent press(QEvent::KeyPress, k, Qt::NoModifier);
            QApplication::sendEvent(w, &press);
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            QApplication::processEvents();
        };
        auto *title = qobject_cast<QLabel *>(find("agentSessionTitle"));
        const auto clickTitle = [title] {
            const QPointF at(4, title->height() / 2.0);
            QMouseEvent release(QEvent::MouseButtonRelease, at, title->mapToGlobal(at), Qt::LeftButton,
                                Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(title, &release);
            QApplication::processEvents();
        };
        const auto titleEdit = [page] { return page->findChild<QLineEdit *>(QStringLiteral("agentTitleRenameEdit")); };
        clickTitle();
        QLineEdit *edit = titleEdit();
        check(edit != nullptr && edit->isVisible() && title != nullptr && !title->isVisible() &&
                  edit->text() == QStringLiteral("会话 0"),
              "智能体 UI：点顶行标题就地变成输入框（带原名）");
        if (edit != nullptr) {
            edit->setText(QStringLiteral("  显卡驱动  "));
            key(edit, Qt::Key_Return);
        }
        check(renames == QStringList{QStringLiteral("s0=显卡驱动")} && titleEdit() == nullptr && title->isVisible(),
              "智能体 UI：标题编辑回车确认，去掉首尾空白后发改名", renames.join(QLatin1Char('|')));
        renames.clear();
        clickTitle();
        if ((edit = titleEdit()) != nullptr) {
            edit->setText(QStringLiteral("不要了"));
            key(edit, Qt::Key_Escape);
        }
        clickTitle();
        if ((edit = titleEdit()) != nullptr) {
            edit->clear();
            key(edit, Qt::Key_Return);
        }
        check(renames.isEmpty() && titleEdit() == nullptr && title->isVisible(),
              "智能体 UI：Esc 与空串都不改名", renames.join(QLatin1Char('|')));

        // 列表双击改名在抽屉打开状态下触发。
        page->openSessionDrawer();
        QApplication::processEvents();
        QListWidgetItem *other = list != nullptr ? list->item(1) : nullptr;  // 「会话 1」
        if (other != nullptr) emit list->itemDoubleClicked(other);
        QApplication::processEvents();
        auto *listEdit = page->findChild<QLineEdit *>(QStringLiteral("agentSessionRenameEdit"));
        check(listEdit != nullptr && listEdit->isVisible() && listEdit->parentWidget() == list->viewport() &&
                  list->visualItemRect(other).contains(listEdit->geometry()) &&
                  listEdit->text() == QStringLiteral("会话 1"),
              "智能体 UI：列表双击会话，就地在那一行出输入框");
        if (listEdit != nullptr) {
            listEdit->setText(QStringLiteral("模组冲突"));
            key(listEdit, Qt::Key_Enter);
        }
        check(renames == QStringList{QStringLiteral("s1=模组冲突")} &&
                  page->findChild<QLineEdit *>(QStringLiteral("agentSessionRenameEdit")) == nullptr,
              "智能体 UI：列表改名回车确认", renames.join(QLatin1Char('|')));
        page->closeSessionDrawer();
        QApplication::processEvents();
        QObject::disconnect(spy);
    }

    // #136：会话抽屉交互：按钮开关、焦点进搜索框/回按钮、Esc 关闭、点外面关闭、选会话关闭并切换、滑条计数。
    {
        window.activateWindow();
        auto *search = qobject_cast<QLineEdit *>(find("agentSessionSearch"));
        auto *chatScroll = qobject_cast<QScrollArea *>(find("agentMessageScroll"));
        check(sessionsBtn != nullptr && search != nullptr && list != nullptr && chatScroll != nullptr,
              "智能体 UI（#136）：抽屉相关控件齐全");
        if (sessionsBtn != nullptr && search != nullptr && list != nullptr && chatScroll != nullptr) {
            // 1) 按钮开关 + 焦点往返
            sessionsBtn->click();
            QApplication::processEvents();
            check(page->isSessionDrawerOpen() && sidebar->isVisible(),
                  "智能体 UI（#136）：点「会话列表」打开抽屉");
            check(search->hasFocus(), "智能体 UI（#136）：打开抽屉时焦点进搜索框",
                  QApplication::focusWidget() != nullptr ? QApplication::focusWidget()->objectName()
                                                         : QStringLiteral("无"));
            sessionsBtn->click();
            QApplication::processEvents();
            check(!page->isSessionDrawerOpen() && !sidebar->isVisible(),
                  "智能体 UI（#136）：再点一次「会话列表」关闭抽屉");
            check(sessionsBtn->hasFocus(), "智能体 UI（#136）：关闭抽屉后焦点回到「会话列表」",
                  QApplication::focusWidget() != nullptr ? QApplication::focusWidget()->objectName()
                                                         : QStringLiteral("无"));

            // 2) Esc 关闭抽屉并交回焦点
            sessionsBtn->click();
            QApplication::processEvents();
            QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
            QApplication::sendEvent(search, &esc);
            QApplication::processEvents();
            check(!page->isSessionDrawerOpen() && !sidebar->isVisible(),
                  "智能体 UI（#136）：按 Esc 关闭抽屉");
            check(sessionsBtn->hasFocus(), "智能体 UI（#136）：Esc 关闭后焦点回到「会话列表」",
                  QApplication::focusWidget() != nullptr ? QApplication::focusWidget()->objectName()
                                                         : QStringLiteral("无"));

            // 3) 点抽屉外面关闭
            sessionsBtn->click();
            QApplication::processEvents();
            const QPoint outsideLocal(chatScroll->viewport()->width() - 20, 40);
            QMouseEvent outsidePress(QEvent::MouseButtonPress, QPointF(outsideLocal),
                                     QPointF(chatScroll->viewport()->mapToGlobal(outsideLocal)),
                                     Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(chatScroll->viewport(), &outsidePress);
            QApplication::processEvents();
            check(!page->isSessionDrawerOpen() && !sidebar->isVisible(),
                  "智能体 UI（#136）：点抽屉外面关闭抽屉");

            // 4) 选中会话：关闭抽屉并发出 sessionSelected 切换到该会话
            QString selectedId;
            const QMetaObject::Connection selectSpy = QObject::connect(
                page, &AgentPage::sessionSelected, page,
                [&selectedId, page](const QString &id) {
                    selectedId = id;
                    page->setCurrentSession(id);
                });
            sessionsBtn->click();
            QApplication::processEvents();
            QListWidgetItem *pick = list->item(1);  // s1
            if (pick != nullptr) {
                list->scrollToItem(pick);
                QApplication::processEvents();
                const QPoint rowCenter = list->visualItemRect(pick).center();
                const QPointF rowGlobal(list->viewport()->mapToGlobal(rowCenter));
                QMouseEvent press(QEvent::MouseButtonPress, QPointF(rowCenter), rowGlobal,
                                  Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QApplication::sendEvent(list->viewport(), &press);
                QMouseEvent release(QEvent::MouseButtonRelease, QPointF(rowCenter), rowGlobal,
                                    Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                QApplication::sendEvent(list->viewport(), &release);
                QApplication::processEvents();
            }
            check(selectedId == QStringLiteral("s1") && page->currentSessionId() == QStringLiteral("s1") &&
                      !page->isSessionDrawerOpen() && !sidebar->isVisible(),
                  "智能体 UI（#136）：选中会话后抽屉关闭且切到该会话", selectedId);
            QObject::disconnect(selectSpy);
            page->setCurrentSession(QStringLiteral("s0"));
            QApplication::processEvents();
        }
    }

    // 106：点「+」后光标直接进输入框（当前已是空会话、没再新建时也一样），若抽屉开着则同时收起。
    if (auto *plus = qobject_cast<QPushButton *>(find("agentNewSessionButton"))) {
        window.activateWindow();
        page->openSessionDrawer();
        QApplication::processEvents();
        list->setFocus();
        QApplication::processEvents();
        plus->click();
        QApplication::processEvents();
        check(page->composer()->hasFocus() && !page->isSessionDrawerOpen(),
              "智能体 UI：点「+」后输入框拿到焦点并收起抽屉",
              QApplication::focusWidget() != nullptr ? QApplication::focusWidget()->objectName() : QStringLiteral("无"));
    }

    // 107：实例下拉（PopMenu）是 Qt::Popup 顶层窗，缺无边框时圆角面外套一圈直角黑框。
    {
        page->showInstanceMenu({{QStringLiteral("a"), QStringLiteral("生存 1.21")}}, QString());
        QApplication::processEvents();
        QWidget *menu = page->instanceMenu();
        const QString problem = menu != nullptr ? popupWindowProblem(menu) : QStringLiteral("没弹出来");
        check(menu != nullptr && menu->isVisible() && problem.isEmpty(), "智能体 UI：实例下拉是无边框 + 半透明的浮层",
              problem);
        if (menu != nullptr) menu->close();
        QApplication::processEvents();
    }

    // 106：实例胶囊没经过 setInstanceChip 时也按两颗字给宽（以前裁成「实 无」）。
    {
        AgentPage fresh;
        auto *chip = fresh.findChild<QPushButton *>(QStringLiteral("agentInstanceLockChip"));
        check(chip != nullptr && chip->minimumWidth() >= chip->layout()->sizeHint().width(),
              "智能体 UI：实例胶囊一建出来就装得下「实例」和值",
              chip != nullptr ? QStringLiteral("%1 < %2").arg(chip->minimumWidth()).arg(chip->layout()->sizeHint().width())
                              : QString());
    }
    page->setMessages({messageFor(true, QStringLiteral("启动就崩溃"),
                                  AgentView::MessageStatus::Complete),
                       messageFor(false,
                                  QStringLiteral("<script>alert(1)</script>\n```\ncode\n```"),
                                  AgentView::MessageStatus::Complete)});
    QApplication::processEvents();
    const QList<AgentMessageView *> views = page->findChildren<AgentMessageView *>();
    check(views.size() == 2, "智能体 UI：两条消息各有视图", QString::number(views.size()));
    bool scriptEscaped = true;
    bool codeRendered = false;
    for (AgentMessageView *view : views) {
        QLabel *body = view->findChild<QLabel *>(QStringLiteral("agentMessageBody"));
        if (body == nullptr) {
            scriptEscaped = false;
            continue;
        }
        scriptEscaped = scriptEscaped && !body->text().contains(QStringLiteral("<script"));
        codeRendered = codeRendered || body->text().contains(QStringLiteral("<pre><code>"));
    }
    check(scriptEscaped, "智能体 UI：消息里的原始 script 被转义");
    check(codeRendered, "智能体 UI：围栏代码块渲染成 pre/code");
    check(AgentMarkdown::toHtml(QStringLiteral("放好材料。\n[[recipe:minecraft:beacon]]\n再取出。\n[[recipe:mine")) ==
              QStringLiteral("<p>放好材料。</p><p>再取出。</p>"),
          "智能体 UI：游戏内回答里的合成表标记不显示出来");
    check(!AgentMarkdown::toHtml(QStringLiteral("<img src=x onerror=1>"))
               .contains(QStringLiteral("<img")),
          "智能体 UI：不生成远程 img");

    // 性能基线：2000 条消息一次性摆进对话流（Stage 4 记录，见 perf-notes）。
    {
        QList<AgentView::Message> many;
        for (int i = 0; i < 2000; ++i) {
            AgentView::Message message;
            message.id = QStringLiteral("perf-%1").arg(i);
            message.user = (i % 2 == 0);
            message.content = QStringLiteral("第 %1 条：启动失败，日志里说缺少前置模组。").arg(i);
            message.status = AgentView::MessageStatus::Complete;
            many.append(message);
        }
        QElapsedTimer timer;
        timer.start();
        page->setMessages(many);
        QApplication::processEvents();
        const qint64 elapsed = timer.elapsed();
        std::printf("[perf] agent-page-2000-messages=%lldms\n", static_cast<long long>(elapsed));
        std::fflush(stdout);
        check(elapsed < 8000, "智能体 UI：2000 条消息渲染在 8 秒内",
              QStringLiteral("%1ms").arg(elapsed));
        check(page->findChildren<AgentMessageView *>().size() >= 2,
              "智能体 UI：大量消息里最后几条仍在");

        // 长会话窗口：一次只摆末尾 200 条，更早的点按钮再补一页（2000 条全摆约 3.8 s）。
        // 计数前先把 deleteLater 的旧视图真的销毁，否则数到的是"待删除"的上一批。
        auto flushDeletes = [] {
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            QApplication::processEvents();
        };
        flushDeletes();
        const int rendered = page->findChildren<AgentMessageView *>().size();
        std::printf("[perf] agent-page-2000-windowed=%d views\n", rendered);
        std::fflush(stdout);
        check(rendered <= 220, "智能体 UI：2000 条消息只渲染末尾一窗", QString::number(rendered));
        auto *loadEarlier = qobject_cast<QPushButton *>(find("agentLoadEarlier"));
        check(loadEarlier != nullptr && loadEarlier->isVisible(),
              "智能体 UI：长会话给出「显示更早的消息」",
              loadEarlier != nullptr ? loadEarlier->text() : QStringLiteral("没找到"));
        const int beforeLoad = rendered;
        if (loadEarlier != nullptr) {
            loadEarlier->click();
            QApplication::processEvents();
        }
        flushDeletes();
        const int afterLoad = page->findChildren<AgentMessageView *>().size();
        check(afterLoad > beforeLoad, "智能体 UI：点一下补回更早的一页",
              QStringLiteral("%1 → %2").arg(beforeLoad).arg(afterLoad));
        page->clearMessages();
        QApplication::processEvents();
        flushDeletes();
        check(page->findChildren<AgentMessageView *>().isEmpty(),
              "智能体 UI：清空消息不留视图");
    }

    // 短会话不出现「显示更早的消息」，所有消息都在。
    {
        QList<AgentView::Message> few;
        for (int i = 0; i < 12; ++i) {
            AgentView::Message message;
            message.id = QStringLiteral("few-%1").arg(i);
            message.user = (i % 2 == 0);
            message.content = QStringLiteral("第 %1 条").arg(i);
            message.status = AgentView::MessageStatus::Complete;
            few.append(message);
        }
        page->setMessages(few);
        QApplication::processEvents();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        auto *loadEarlierFew = qobject_cast<QPushButton *>(find("agentLoadEarlier"));
        check(page->findChildren<AgentMessageView *>().size() == 12,
              "智能体 UI：短会话全部渲染",
              QString::number(page->findChildren<AgentMessageView *>().size()));
        check(loadEarlierFew == nullptr || !loadEarlierFew->isVisible(),
              "智能体 UI：短会话不出现「显示更早的消息」");
        page->clearMessages();
        QApplication::processEvents();
    }

    // 滚动跟随：底部文本更新只在本来就贴底时跟随；上翻后不抢位置；Ctrl+End 回到底部。
    {
        auto *scroll = qobject_cast<QScrollArea *>(find("agentMessageScroll"));
        check(scroll != nullptr, "智能体 UI：找得到对话滚动区");
        if (scroll != nullptr) {
            QList<AgentView::Message> many;
            for (int i = 0; i < 40; ++i) {
                AgentView::Message message;
                message.id = QStringLiteral("scroll-%1").arg(i);
                message.user = false;
                message.content =
                    QStringLiteral("第 %1 条消息：这是一段用来撑高对话流的正文。").arg(i);
                message.status = AgentView::MessageStatus::Complete;
                many.append(message);
            }
            many.first().reasoning = QStringLiteral("先看日志，再看模组清单。");
            page->setMessages(many);
            QScrollBar *bar = scroll->verticalScrollBar();
            // 消息行的几何是排队算的：等到真的溢出，再看跟随行为。
            for (int i = 0; i < 100 && bar->maximum() <= 0; ++i) {
                QApplication::processEvents();
                QThread::msleep(5);
            }
            check(bar->maximum() > 0, "智能体 UI：对话流可以滚动",
                  QString::number(bar->maximum()));
            check(bar->value() == bar->maximum(), "智能体 UI：切会话后贴在底部",
                  QStringLiteral("%1/%2").arg(bar->value()).arg(bar->maximum()));

            // 上翻到顶后，底部文本更新不再把画面拽回最下方。
            bar->setValue(0);
            QApplication::processEvents();
            AgentView::Message updated = many.last();
            updated.content += QStringLiteral("（继续输出）");
            page->upsertMessage(updated);
            QApplication::processEvents();
            check(bar->value() == 0, "智能体 UI：上翻后文本更新不强制回到最下方",
                  QStringLiteral("%1/%2").arg(bar->value()).arg(bar->maximum()));

            // 展开/折叠顶部那条的思考过程也不抢滚动位置。
            const QList<QToolButton *> toggles =
                page->findChildren<QToolButton *>(QStringLiteral("agentReasoningToggle"));
            if (!toggles.isEmpty()) {
                toggles.first()->click();
                QApplication::processEvents();
                check(bar->value() == 0, "智能体 UI：展开/折叠思考过程不抢滚动位置",
                      QString::number(bar->value()));
            }

            // 点思考正文就折叠 / 展开（不用非得去点那一行「思考过程」）。
            // 认准**同一条消息**上的那一对按钮与正文：`findChildren` 的顺序不保证。
            // 按消息 id 认那一块：`findChild` 会命中窗外的/已被清掉的那一条，拿错了就测不准。
            AgentMessageView *target = nullptr;
            for (AgentMessageView *view : page->findChildren<AgentMessageView *>()) {
                if (view->messageId() == many.first().id) target = view;
            }
            auto *reasoning = target != nullptr
                                  ? target->findChild<QLabel *>(QStringLiteral("agentReasoningLabel"))
                                  : nullptr;
            QToolButton *reasoningToggle =
                target != nullptr ? target->findChild<QToolButton *>(
                                        QStringLiteral("agentReasoningToggle"))
                                  : nullptr;
            if (reasoning != nullptr && reasoningToggle != nullptr) {
                reasoningToggle->setChecked(true);
                QApplication::processEvents();
                check(reasoning->isVisible(), "智能体 UI：展开后思考正文在");
                const QPoint center = reasoning->rect().center();
                const QPointF global(reasoning->mapToGlobal(center));
                QMouseEvent press(QEvent::MouseButtonPress, QPointF(center), global,
                                  Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QMouseEvent release(QEvent::MouseButtonRelease, QPointF(center), global,
                                    Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                QApplication::sendEvent(reasoning, &press);
                QApplication::sendEvent(reasoning, &release);
                QApplication::processEvents();
                check(!reasoningToggle->isChecked() && !reasoning->isVisible(),
                      "智能体 UI：点一下思考正文就折叠");
                check(reasoningToggle->text().contains(QStringLiteral("已折叠")),
                      "智能体 UI：折叠后按钮上写清有多长", reasoningToggle->text());
                check(reasoningToggle->toolTip() == QStringLiteral("展开思考过程") &&
                          !reasoningToggle->toolTip().contains(QStringLiteral("点一下")) &&
                          reasoning->toolTip() == QStringLiteral("折叠或展开思考过程") &&
                          !reasoning->toolTip().contains(QStringLiteral("点一下")),
                      "智能体 UI：折叠态提示文字为书面写法（不含「点一下」）",
                      reasoningToggle->toolTip() + QStringLiteral(" | ") + reasoning->toolTip());
                // 再点一下展开回去。
                QApplication::sendEvent(reasoning, &press);
                QApplication::sendEvent(reasoning, &release);
                QApplication::processEvents();
                check(reasoningToggle->isChecked(), "智能体 UI：再点一下展开回去");
                check(reasoningToggle->toolTip() == QStringLiteral("折叠思考过程"),
                      "智能体 UI：展开态提示文字为「折叠思考过程」", reasoningToggle->toolTip());
                // 拖选文字（按下与松开隔得远）不算点击。
                const QPoint far = center + QPoint(60, 0);
                QMouseEvent press2(QEvent::MouseButtonPress, QPointF(center), global,
                                   Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QMouseEvent release2(QEvent::MouseButtonRelease, QPointF(far),
                                     QPointF(reasoning->mapToGlobal(far)), Qt::LeftButton,
                                     Qt::NoButton, Qt::NoModifier);
                QApplication::sendEvent(reasoning, &press2);
                QApplication::sendEvent(reasoning, &release2);
                QApplication::processEvents();
                check(reasoningToggle->isChecked(), "智能体 UI：拖选思考文字不会把它折叠掉");
                reasoningToggle->setChecked(false);
                QApplication::processEvents();
            }

            // 折叠态思考过程字数按渲染后的纯文本计算：去掉 Markdown 标记、换行及 UTF-16 代理对重复计数。
            {
                AgentView::Message mdReasoning;
                mdReasoning.id = QStringLiteral("reasoning-count-msg");
                mdReasoning.reasoning = QStringLiteral(
                    "**先看** `a & b`\n\n- 第一<项>\n- 🔍\n");
                mdReasoning.content = QStringLiteral("答复");
                AgentMessageView view(mdReasoning);
                auto *toggle =
                    view.findChild<QToolButton *>(QStringLiteral("agentReasoningToggle"));
                // 渲染后纯文本为：先看 a & b / 第一<项> / 🔍（去掉换行后共 8+5+1 = 14 字）
                const int expected = 14;
                check(AgentMessageView::reasoningCharCount(mdReasoning.reasoning) == expected,
                      "智能体 UI：思考字数 helper 按渲染纯文本计数（排除标记、换行，emoji 计 1）",
                      QString::number(
                          AgentMessageView::reasoningCharCount(mdReasoning.reasoning)));
                check(toggle != nullptr &&
                          toggle->text() ==
                              QStringLiteral("思考过程（已折叠 · %1 字）").arg(expected),
                      "智能体 UI：折叠按钮显示渲染纯文本字数",
                      toggle != nullptr ? toggle->text() : QStringLiteral("<null>"));
                mdReasoning.reasoning = QStringLiteral("你好\n\n世界");
                view.setMessage(mdReasoning);
                check(toggle != nullptr &&
                          toggle->text() == QStringLiteral("思考过程（已折叠 · 4 字）"),
                      "智能体 UI：更新思考内容后折叠字数同步刷新（空行分段不计入）",
                      toggle != nullptr ? toggle->text() : QStringLiteral("<null>"));
                mdReasoning.reasoning = QStringLiteral("你好\n世界");
                view.setMessage(mdReasoning);
                check(toggle != nullptr &&
                          toggle->text() == QStringLiteral("思考过程（已折叠 · 5 字）"),
                      "智能体 UI：单换行在 HTML 段落内折为空格时与渲染纯文本一致",
                      toggle != nullptr ? toggle->text() : QStringLiteral("<null>"));
            }

            // Ctrl+End 回到底部，之后的新内容继续跟随。
            QKeyEvent endKey(QEvent::KeyPress, Qt::Key_End, Qt::ControlModifier);
            QApplication::sendEvent(scroll->viewport(), &endKey);
            QApplication::processEvents();
            check(bar->value() == bar->maximum(), "智能体 UI：Ctrl+End 回到最新消息",
                  QStringLiteral("%1/%2").arg(bar->value()).arg(bar->maximum()));
            AgentView::Message follow = many.last();
            follow.content += QStringLiteral("（再一行）");
            page->upsertMessage(follow);
            QApplication::processEvents();
            check(bar->value() == bar->maximum(), "智能体 UI：贴底后更新继续跟随",
                  QStringLiteral("%1/%2").arg(bar->value()).arg(bar->maximum()));

            // 回归：开启 SmoothWheel 后，流式更新叠加向上滚轮不回弹、不中断缓动，且 8 px 内微小上滚同样脱粘。
            {
                const bool prevAnim = Anim::enabled();
                Anim::setEnabled(true);
                QWidget *viewport = scroll->viewport();
                const QPointF center(viewport->width() / 2.0, viewport->height() / 2.0);
                const auto sendWheel = [viewport, &center](const QPoint &pixelDelta,
                                                           const QPoint &angleDelta) {
                    QWheelEvent wheel(center, viewport->mapToGlobal(center), pixelDelta,
                                      angleDelta, Qt::NoButton, Qt::NoModifier,
                                      Qt::NoScrollPhase, false);
                    QApplication::sendEvent(viewport, &wheel);
                };
                const auto pumpUntilGrown = [bar](int prevMax) {
                    for (int i = 0; i < 40 && bar->maximum() <= prevMax; ++i) {
                        QApplication::processEvents();
                        QThread::msleep(5);
                    }
                    QApplication::processEvents();
                };

                // 1) 向上一格滚轮（SmoothWheel 异步缓动）+ 立即及缓动期间连续流式追加新段落。
                const int startBottom = bar->maximum();
                int lastValue = bar->value();
                bool rebounded = false;
                AgentView::Message streamingTail = follow;
                sendWheel(QPoint(), QPoint(0, 120));
                for (int step = 0; step < 10; ++step) {
                    streamingTail.status = AgentView::MessageStatus::Streaming;
                    streamingTail.content +=
                        QStringLiteral("\n\n第 %1 段流式追加正文用来持续撑高对话流。").arg(step);
                    page->upsertMessageBatched(streamingTail);
                    QElapsedTimer wait;
                    wait.start();
                    while (wait.elapsed() < 25) {
                        QApplication::processEvents(QEventLoop::AllEvents, 5);
                        const int v = bar->value();
                        if (v > lastValue) rebounded = true;
                        lastValue = v;
                    }
                }
                const int finalUp = bar->value();
                check(!rebounded && finalUp < startBottom,
                      "智能体 UI：流式更新时向上滚轮单调上移不回弹",
                      QStringLiteral("start=%1 final=%2 max=%3 rebounded=%4")
                          .arg(startBottom)
                          .arg(finalUp)
                          .arg(bar->maximum())
                          .arg(rebounded ? 1 : 0));

                // 2) 回到最底后，高分辨率小步进上滚（落在旧 8 px 容差内），流式长高也不拉回底部。
                QApplication::sendEvent(viewport, &endKey);
                QApplication::processEvents();
                Anim::setEnabled(false);
                const int beforeTiny = bar->value();
                const int beforeTinyMax = bar->maximum();
                sendWheel(QPoint(), QPoint(0, 8));
                QApplication::processEvents();
                const int afterTiny = bar->value();
                streamingTail.status = AgentView::MessageStatus::Streaming;
                streamingTail.content +=
                    QStringLiteral("\n\n微小上滚后的追加段落 1\n\n微小上滚后的追加段落 2");
                page->upsertMessage(streamingTail);
                pumpUntilGrown(beforeTinyMax);
                check(afterTiny < beforeTiny && afterTiny >= beforeTiny - 8 &&
                          bar->maximum() > beforeTinyMax && bar->value() == afterTiny,
                      "智能体 UI：8 px 容差内微小上滚也脱粘不被拉回底部",
                      QStringLiteral("before=%1 afterTiny=%2 now=%3 max=%4/%5")
                          .arg(beforeTiny)
                          .arg(afterTiny)
                          .arg(bar->value())
                          .arg(beforeTinyMax)
                          .arg(bar->maximum()));

                // 3) 换行高度和每格滚动步长因平台而异，用真实滚轮事件滚到底再验证跟随。
                for (int step = 0; step < 8 && bar->value() < bar->maximum(); ++step) {
                    const int before = bar->value();
                    sendWheel(QPoint(), QPoint(0, -120));
                    QApplication::processEvents();
                    if (bar->value() <= before) break;
                }
                check(bar->value() == bar->maximum(), "智能体 UI：向下滚轮可回到消息底部",
                      QStringLiteral("%1/%2").arg(bar->value()).arg(bar->maximum()));
                const int beforeResumeMax = bar->maximum();
                streamingTail.content +=
                    QStringLiteral("\n\n滚回底部后的追加段落 1\n\n滚回底部后的追加段落 2");
                page->upsertMessage(streamingTail);
                pumpUntilGrown(beforeResumeMax);
                check(bar->maximum() > beforeResumeMax && bar->value() == bar->maximum(),
                      "智能体 UI：滚回底部后恢复贴底跟随",
                      QStringLiteral("value=%1 max=%2/%3")
                          .arg(bar->value())
                          .arg(beforeResumeMax)
                          .arg(bar->maximum()));

                Anim::setEnabled(prevAnim);
            }
            page->clearMessages();
            QApplication::processEvents();
        }
    }

    // 流式增量（#240）：一段正文只排一次字。连着十几口增量攒到下一轮事件循环里，
    // 每口都不是「最新那份」的旧正文；最后一版（状态非 Streaming）一落地就生效——
    // 这就是调用方随后读界面时看到的那一份。
    {
        AgentView::Message streaming;
        streaming.id = QStringLiteral("stream-1");
        streaming.user = false;
        streaming.status = AgentView::MessageStatus::Streaming;
        streaming.content = QStringLiteral("日志里说缺少前置模组");
        page->upsertMessage(streaming);
        QApplication::processEvents();

        auto bodyText = [page] {
            for (AgentMessageView *view : page->findChildren<AgentMessageView *>()) {
                if (view->messageId() != QStringLiteral("stream-1")) continue;
                auto *body = view->findChild<QLabel *>(QStringLiteral("agentMessageBody"));
                return body != nullptr ? body->text() : QString();
            }
            return QString();
        };
        for (int i = 0; i < 12; ++i) {
            AgentView::Message delta = streaming;
            delta.content += QStringLiteral("；第 %1 段").arg(i);
            page->upsertMessageBatched(delta);
        }
        check(bodyText() == AgentMarkdown::toHtml(streaming.content),
              "智能体 UI：同一轮里的十几口增量先攒着，不逐口重排", bodyText());
        const QList<AgentMessageView *> streamingViews = page->findChildren<AgentMessageView *>();
        int streamViews = 0;
        for (AgentMessageView *view : streamingViews) {
            if (view->messageId() == QStringLiteral("stream-1")) ++streamViews;
        }
        check(streamViews == 1, "智能体 UI：攒着的增量不会多建一条消息视图",
              QString::number(streamViews));

        // 收尾那一发（Complete）立刻落地：此后读界面必须是最新正文。
        AgentView::Message finished = streaming;
        finished.content += QStringLiteral("；收尾");
        finished.status = AgentView::MessageStatus::Complete;
        page->upsertMessage(finished);
        check(bodyText().contains(QStringLiteral("；收尾")),
              "智能体 UI：收尾那一份立刻上屏，不等下一轮", bodyText());
        // 再补一口流式增量、然后 processEvents：只落地最后那一版，不会把正文写回旧样子。
        AgentView::Message late = finished;
        late.status = AgentView::MessageStatus::Streaming;
        late.content += QStringLiteral("；又一段");
        page->upsertMessageBatched(late);
        page->upsertMessage(finished);
        QApplication::processEvents();
        check(!bodyText().contains(QStringLiteral("；又一段")) &&
                  bodyText().contains(QStringLiteral("；收尾")),
              "智能体 UI：收尾后迟到的攒稿不会把正文改回旧样子", bodyText());

        // 实测口径（docs/dev/perf-notes/AGENT_STAGE4.md §2）：同一条长正文上 200 口增量，
        // 逐口直排 vs 攒到下一轮再排。两边都含最后一次 processEvents（真正排字的那一次）。
        {
            AgentView::Message longMessage = finished;
            longMessage.content = QString(4000, QChar(u'字'));
            page->setMessages({longMessage});
            QApplication::processEvents();
            QElapsedTimer directClock;
            directClock.start();
            for (int i = 0; i < 200; ++i) {
                AgentView::Message delta = longMessage;
                delta.status = AgentView::MessageStatus::Streaming;
                delta.content.append(QString::number(i));
                page->upsertMessage(delta);
            }
            QApplication::processEvents();
            const qint64 directMs = directClock.elapsed();
            std::printf("[perf] agent-stream-200-direct=%lldms\n", static_cast<long long>(directMs));
            std::fflush(stdout);

            QElapsedTimer batchedClock;
            batchedClock.start();
            for (int i = 0; i < 200; ++i) {
                AgentView::Message delta = longMessage;
                delta.status = AgentView::MessageStatus::Streaming;
                delta.content.append(QStringLiteral("批")).append(QString::number(i));
                page->upsertMessageBatched(delta);
            }
            QApplication::processEvents();
            const qint64 batchedMs = batchedClock.elapsed();
            std::printf("[perf] agent-stream-200-batched=%lldms\n", static_cast<long long>(batchedMs));
            std::fflush(stdout);
            check(batchedMs <= directMs,
                  "智能体 UI：攒着再排不比逐口重排慢",
                  QStringLiteral("direct=%1ms batched=%2ms").arg(directMs).arg(batchedMs));
        }

        // 切会话 / 清空会把攒着的稿子丢掉，不会落到下一份会话里。
        page->upsertMessageBatched(late);
        page->clearMessages();
        // 清空会把视图排给 deleteLater，这一轮事件循环里它们还在。
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QApplication::processEvents();
        check(page->findChildren<AgentMessageView *>().isEmpty(),
              "智能体 UI：清空时丢掉攒着的增量",
              QString::number(page->findChildren<AgentMessageView *>().size()));
    }

    AgentView::ToolCard toolCard;
    toolCard.id = QStringLiteral("call-1");
    toolCard.title = QStringLiteral("查看目录概况");
    toolCard.summary = QStringLiteral("目录：2 个文件");
    toolCard.detail = QStringLiteral("{}");
    toolCard.status = AgentView::ToolCardStatus::Done;
    page->upsertToolCard(toolCard);
    QApplication::processEvents();
    auto *toolView = page->findChild<AgentToolCard *>();
    check(toolView != nullptr && toolView->cardId() == QStringLiteral("call-1"),
          "智能体 UI：工具卡可按 id 更新",
          QStringLiteral("count=%1 id=%2").arg(page->findChildren<AgentToolCard *>().size())
              .arg(toolView != nullptr ? toolView->cardId() : QStringLiteral("<null>")));
    check(toolView != nullptr &&
              toolView->findChild<QLabel *>(QStringLiteral("agentToolTitle")) != nullptr,
          "智能体 UI：工具卡有标题");
    // 联网卡：收起一句话；展开逐行列搜索词与网页，标题转义，点网页交给系统浏览器。
    {
        AgentView::ToolCard web;
        web.id = QStringLiteral("web:m1");
        web.title = QStringLiteral("搜索 1 次，读取 1 个网页");
        web.status = AgentView::ToolCardStatus::Done;
        web.web = {{true, QStringLiteral("机械动力 刷铁机"), {}, {}},
                   {false, QStringLiteral("mcmod.cn · <b>刷铁机</b>"), QStringLiteral("https://mcmod.cn/post/1.html"), {}},
                   {false, QStringLiteral("a.example"), QStringLiteral("https://a.example/"), QStringLiteral("目标返回 HTTP 404。")}};
        AgentToolCard view(web);
        view.resize(600, 200);
        view.show();
        auto *title = view.findChild<QLabel *>(QStringLiteral("agentToolTitle"));
        auto *detail = view.findChild<QLabel *>(QStringLiteral("agentToolDetail"));
        auto *toggle = view.findChild<QToolButton *>(QStringLiteral("agentToolToggle"));
        check(title->text() == web.title && !detail->isVisible() &&
                  !view.findChild<QLabel *>(QStringLiteral("agentToolSummary"))->isVisible(),
              "联网卡：收起时只有一句话", title->text());
        toggle->click();
        check(detail->isVisible() && detail->text().contains(QStringLiteral("机械动力 刷铁机")) &&
                  detail->text().contains(QStringLiteral("&lt;b&gt;刷铁机")) &&
                  detail->text().contains(QStringLiteral("href=\"https://mcmod.cn/post/1.html\"")) &&
                  detail->text().contains(QStringLiteral("HTTP 404")) && detail->openExternalLinks(),
              "联网卡：展开后有搜索词、可点的网页和没读到的原因", detail->text());
    }
    // 确认卡只占自己要的高度，不去分对话列的空余；去向写在「外发」一行，不再写一遍目标。
    {
        QWidget host;
        auto *hostLayout = new QVBoxLayout(&host);
        auto *card = new AgentApprovalCard(&host);
        hostLayout->addWidget(card);
        hostLayout->addStretch(0);
        card->setRequest(QJsonObject{
            {QStringLiteral("approvalId"), QStringLiteral("web")},
            {QStringLiteral("target"), QStringLiteral("files.example.org")},
            {QStringLiteral("preview"), QStringLiteral("https://files.example.org/")},
            {QStringLiteral("webUrlUnseen"), true},
            {QStringLiteral("autoSafeReason"), QStringLiteral("此网址不是搜索结果，也未在对话中出现。")},
            {QStringLiteral("egress"), QJsonObject{{QStringLiteral("kind"), QStringLiteral("web")},
                                                   {QStringLiteral("reason"), QStringLiteral("网址将发送至 Exa。")}}}});
        host.resize(700, 700);
        host.show();
        QTest::qWait(50);
        check(card->height() == card->heightForWidth(card->width()) &&
                  !card->findChild<QLabel *>(QStringLiteral("agentApprovalTarget"))->isVisible() &&
                  card->findChild<QLabel *>(QStringLiteral("agentApprovalReason"))->isVisible(),
              "联网确认卡：不被拉高，写明没出现过的网址", QString::number(card->height()));
    }
    // 只调了工具、没说话的助手消息不占位；开始出字就回来。
    {
        QWidget host;
        auto *hostLayout = new QVBoxLayout(&host);
        AgentView::Message silent;
        silent.id = QStringLiteral("silent");
        auto *view = new AgentMessageView(silent, &host);
        hostLayout->addWidget(view);
        host.show();
        QApplication::processEvents();
        const bool collapsed = !view->isVisible();
        silent.content = QStringLiteral("查到了");
        view->setMessage(silent);
        check(collapsed && view->isVisible(), "智能体 UI：没有内容的助手消息不占位，出字后显示");
    }
    // 回答里的链接：真点一下，交给系统浏览器的就是那个网址。测试里接管 https，不打开浏览器。
    {
        LinkProbe probe;
        QDesktopServices::setUrlHandler(QStringLiteral("https"), &probe, "open");
        QDesktopServices::setUrlHandler(QStringLiteral("file"), &probe, "open");
        const auto clickBody = [&probe](const QString &content) {
            probe.opened.clear();
            AgentView::Message message;
            message.id = QStringLiteral("link");
            message.content = content;
            AgentMessageView view(message);
            view.resize(600, 120);
            view.show();
            QApplication::processEvents();
            auto *body = view.findChild<QLabel *>(QStringLiteral("agentMessageBody"));
            QTest::mouseMove(body, QPoint(24, body->height() / 2));
            QTest::mouseClick(body, Qt::LeftButton, Qt::NoModifier, QPoint(24, body->height() / 2));
            return probe.opened;
        };
        const QStringList web = clickBody(QStringLiteral("https://a.example/p"));
        check(web == QStringList{QStringLiteral("https://a.example/p")}, "回答里的网址点了会去打开", web.join(QLatin1Char(' ')));
        const QStringList local = clickBody(QStringLiteral("[打开文件](file:///C:/Windows/notepad.exe)"));
        check(local.isEmpty(), "回答里非 http/https 的链接点了不打开", local.join(QLatin1Char(' ')));
        QDesktopServices::unsetUrlHandler(QStringLiteral("https"));
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }
    // #563 N8：用户取消的卡写「已取消」，失败的卡仍写「失败」；已取消不带字段罗列。
    {
        AgentView::ToolCard cancelled;
        cancelled.id = QStringLiteral("call-cancel");
        cancelled.title = QStringLiteral("安装并启动");
        cancelled.summary = QStringLiteral("未做任何改动。");
        cancelled.rawDetail = QStringLiteral("{\n  \"denied\": true,\n  \"errorCode\": \"permission_denied\"\n}");
        cancelled.status = AgentView::ToolCardStatus::Cancelled;
        AgentView::ToolCard failed = cancelled;
        failed.id = QStringLiteral("call-failed");
        // 规则拒绝：给模型的句子带参数名，卡片摘要走 cardText 取玩家那句。
        {
            const QJsonObject ruled{{QStringLiteral("cardReason"), QStringLiteral("修复进行中，暂时不能直接修改原实例。")}};
            const AgentToolDetailText::CardText text = AgentToolDetailText::cardText(
                QStringLiteral("mods.setEnabled"), false, Agent::ErrorKind::ToolError,
                QStringLiteral("修复事务进行中，不能直接修改原实例。请带 workspaceId 调用。"), ruled);
            failed.summary = text.summary;
        }
        failed.status = AgentView::ToolCardStatus::Error;
        AgentToolCard cancelledView(cancelled);
        AgentToolCard failedView(failed);
        const QString cancelledText = cancelledView.findChild<QLabel *>(QStringLiteral("agentToolSummary")) != nullptr
                                          ? cancelledView.findChild<QLabel *>(QStringLiteral("agentToolSummary"))->text()
                                          : QString();
        const QString failedText = failedView.findChild<QLabel *>(QStringLiteral("agentToolSummary")) != nullptr
                                       ? failedView.findChild<QLabel *>(QStringLiteral("agentToolSummary"))->text()
                                       : QString();
        check(cancelledText.endsWith(QStringLiteral("已取消")) && !cancelledText.contains(QStringLiteral("失败")) &&
                  !cancelledText.contains(QStringLiteral("denied")) && !cancelledText.contains(QStringLiteral("errorCode")),
              "★ 智能体 UI：用户取消的工具卡状态是「已取消」，不是失败，摘要没有字段名（N8）", cancelledText);
        check(failedText.endsWith(QStringLiteral("失败")) && failedText.contains(QStringLiteral("暂时不能直接修改原实例")) &&
                  !failedText.contains(QStringLiteral("workspaceId")),
              "★ 智能体 UI：规则拒绝的工具卡仍是「失败」，摘要是玩家看得懂的句子、没有参数名（N8 R1）", failedText);
        auto *cancelledDetail = cancelledView.findChild<QLabel *>(QStringLiteral("agentToolDetail"));
        auto *cancelledToggle = cancelledView.findChild<QToolButton *>(QStringLiteral("agentToolToggle"));
        check(cancelledDetail != nullptr && cancelledDetail->text().isEmpty() && cancelledToggle != nullptr &&
                  !cancelledToggle->isHidden(),
              "智能体 UI：已取消的卡正文没有字段罗列，原始字段仍能从「原始数据」看到（N8）");
    }

    QJsonObject approval{{QStringLiteral("approvalId"), QStringLiteral("a1")},
                         {QStringLiteral("tool"), QStringLiteral("fs.write")},
                         {QStringLiteral("displayName"), QStringLiteral("写入文本配置")},
                         {QStringLiteral("target"), QStringLiteral("config/a.toml")},
                         {QStringLiteral("summary"), QStringLiteral("写入 1 个文件")},
                         {QStringLiteral("preview"), QStringLiteral("配置预览")},
                         {QStringLiteral("diff"), QStringLiteral("- old") + QChar(10) + QStringLiteral("+ new")},
                         {QStringLiteral("backupHint"), QStringLiteral("写前备份")},
                         {QStringLiteral("sessionAllowAvailable"), false},
                         {QStringLiteral("egress"),
                          QJsonObject{{QStringLiteral("kind"), QStringLiteral("config-file")},
                                      {QStringLiteral("reason"), QStringLiteral("逐次确认")}}}};
    // 没有技能胶囊与旧 Auto-safe 胶囊；单独的胶囊行已删，思考胶囊在输入框底栏。
    check(page->findChildren<QPushButton *>(QRegularExpression(QStringLiteral("^agentSkill_"))).isEmpty(),
          "智能体 UI：没有模式胶囊（agentSkill_*）");
    check(page->findChild<QPushButton *>(QStringLiteral("agentAutoSafeButton")) == nullptr,
          "智能体 UI：旧 Auto-safe 胶囊已移除");
    check(page->findChild<QWidget *>(QStringLiteral("agentChipBar")) == nullptr,
          "智能体 UI：输入框上方的胶囊行已删除");

    // 权限档下拉选择器（#317 E5）：位于输入框工具条里，默认「自动审批」，支持点击与键盘选档。
    auto *permComposerRow = page->findChild<QWidget *>(QStringLiteral("agentComposerRow"));
    auto *permBtn = permComposerRow != nullptr
                        ? permComposerRow->findChild<QPushButton *>(QStringLiteral("agentPermissionButton"))
                        : nullptr;
    check(permBtn != nullptr && !permBtn->isHidden(),
          "智能体 UI：输入框里存在权限档下拉按钮 agentPermissionButton");
    check(page->permissionMode() == QStringLiteral("auto") &&
              page->permissionModeText() == QStringLiteral("自动审批"),
          "智能体 UI：权限档默认自动审批", page->permissionModeText());
    QStringList chosenModes;
    QObject::connect(page, &AgentPage::permissionModeChosen, page,
                     [&chosenModes](const QString &mode) { chosenModes.append(mode); });
    if (permBtn != nullptr) permBtn->click();
    QApplication::processEvents();
    QWidget *permMenu = page->permissionMenu();
    check(permMenu != nullptr && permMenu->isVisible(), "智能体 UI：点权限档按钮展开浮层菜单");
    auto *optAsk = permMenu != nullptr
                       ? permMenu->findChild<QPushButton *>(QStringLiteral("agentPermissionOption_ask"))
                       : nullptr;
    auto *optAuto = permMenu != nullptr
                        ? permMenu->findChild<QPushButton *>(QStringLiteral("agentPermissionOption_auto"))
                        : nullptr;
    auto *optFull = permMenu != nullptr
                        ? permMenu->findChild<QPushButton *>(QStringLiteral("agentPermissionOption_full"))
                        : nullptr;
    check(optAsk != nullptr && optAuto != nullptr && optFull != nullptr &&
              optAuto->property("on").toBool() && !optAsk->property("on").toBool(),
          "智能体 UI：菜单含三档且当前档高亮");
    if (permMenu != nullptr && permComposerRow != nullptr && permComposerRow->width() > 0) {
        check(permMenu->width() <= permComposerRow->width(),
              "智能体 UI：权限档菜单宽度不超过输入框宽度",
              QStringLiteral("menu=%1 composer=%2").arg(permMenu->width()).arg(permComposerRow->width()));
        check(permMenu->width() >= 420 || permMenu->width() == permComposerRow->width(),
              "智能体 UI：中文说明行按最长文本给足宽度不拆词",
              QStringLiteral("menu=%1").arg(permMenu->width()));
    }
    if (optFull != nullptr) optFull->click();
    QApplication::processEvents();
    check(page->permissionMode() == QStringLiteral("full") &&
              page->permissionModeText() == QStringLiteral("完全访问") &&
              chosenModes == QStringList{QStringLiteral("full")},
          "智能体 UI：选中完全访问后更新按钮文案并发出信号", page->permissionModeText());
    // 键盘交互：回车打开、方向键切换、Esc 关闭。
    if (permBtn != nullptr) {
        QKeyEvent enterKey(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
        QApplication::sendEvent(permBtn, &enterKey);
        QApplication::processEvents();
    }
    check(page->permissionMenu() != nullptr && page->permissionMenu()->isVisible(),
          "智能体 UI：权限档按钮按回车打开菜单");
    if (page->permissionMenu() != nullptr) {
        QKeyEvent escKey(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QApplication::sendEvent(page->permissionMenu(), &escKey);
        QApplication::processEvents();
    }
    check(page->permissionMenu() == nullptr || !page->permissionMenu()->isVisible(),
          "智能体 UI：权限档菜单按 Esc 关闭");
    page->setPermissionMode(QStringLiteral("auto"));

    // 「已自动执行」卡（#317 E5）：标题、工具名、摘要、还原按钮、已还原禁用态与错误提示。
    {
        QString undoneId;
        QObject::connect(page, &AgentPage::autoExecutedUndoRequested, page,
                         [&undoneId](const QString &id) { undoneId = id; });
        AgentView::AutoExecutedCard card;
        card.id = QStringLiteral("ui-auto-1");
        card.toolName = QStringLiteral("resources.install");
        card.displayName = QStringLiteral("安装资源");
        card.summary = QStringLiteral("已安装 Sodium 0.5.8");
        card.undoLabel = QStringLiteral("还原");
        card.canUndo = true;
        page->upsertAutoExecutedCard(card);
        QApplication::processEvents();
        auto *cardWidget = page->findChild<AgentAutoExecutedCard *>();
        auto *undoBtn = cardWidget != nullptr
                            ? cardWidget->findChild<QPushButton *>(
                                  QStringLiteral("agentAutoExecutedUndoButton"))
                            : nullptr;
        auto *titleLbl = cardWidget != nullptr
                             ? cardWidget->findChild<QLabel *>(
                                   QStringLiteral("agentAutoExecutedTitle"))
                             : nullptr;
        check(cardWidget != nullptr && titleLbl != nullptr &&
                  titleLbl->text() == QStringLiteral("已自动执行") && undoBtn != nullptr &&
                  undoBtn->isEnabled() && undoBtn->text() == QStringLiteral("还原"),
              "智能体 UI：已自动执行卡渲染标题与还原按钮");
        if (undoBtn != nullptr) undoBtn->click();
        QApplication::processEvents();
        check(undoneId == QStringLiteral("ui-auto-1"),
              "智能体 UI：点已自动执行卡还原按钮发出 undoRequested");
        card.errorText = QStringLiteral("备份文件缺失");
        page->upsertAutoExecutedCard(card);
        QApplication::processEvents();
        auto *errLbl = cardWidget != nullptr
                           ? cardWidget->findChild<QLabel *>(
                                 QStringLiteral("agentAutoExecutedError"))
                           : nullptr;
        check(errLbl != nullptr && !errLbl->isHidden() &&
                  errLbl->text() == QStringLiteral("备份文件缺失"),
              "智能体 UI：还原失败时在卡片上展示失败原因");
        card.undone = true;
        card.errorText.clear();
        page->upsertAutoExecutedCard(card);
        QApplication::processEvents();
        check(undoBtn != nullptr && !undoBtn->isEnabled() &&
                  undoBtn->text() == QStringLiteral("已还原"),
              "智能体 UI：还原成功后按钮变成禁用的「已还原」");
        page->clearAutoExecutedCards();
    }

    page->setWorkflowStatus(QStringLiteral("模式：实例诊断 · 阶段：collect"));
    QApplication::processEvents();
    auto *statusLabel = page->findChild<QLabel *>(QStringLiteral("agentWorkflowStatus"));
    check(statusLabel != nullptr && statusLabel->isVisible() &&
              statusLabel->text().contains(QStringLiteral("实例诊断")),
          "智能体 UI：工作流状态行可见");
    page->setWorkflowStatus(QString());
    QApplication::processEvents();
    check(statusLabel != nullptr && !statusLabel->isVisible(),
          "智能体 UI：状态行为空时收起");

    // MCP 服务器页（Stage 2A）：本机权限提示、服务器行、连接按钮、空态。
    {
        AgentMcpPage mcpPage;
        AgentView::McpServerRow row;
        row.id = QStringLiteral("srv-1");
        row.name = QStringLiteral("测试服务器");
        row.command = QStringLiteral("C:/Servers/mcp/server.exe");
        row.identityShort = QStringLiteral("abcdef123456");
        row.state = QStringLiteral("ready");
        row.enabled = true;
        row.toolCount = 3;
        mcpPage.setServers({row});
        mcpPage.show();
        QApplication::processEvents();
        auto *note = mcpPage.findChild<QLabel *>(QStringLiteral("agentMcpNote"));
        check(note != nullptr && note->text().contains(QStringLiteral("Windows 用户权限")),
              "智能体 UI：MCP 页写明本机用户权限");
        auto *name = mcpPage.findChild<QLabel *>(QStringLiteral("agentMcpRowName"));
        check(name != nullptr && name->text() == QStringLiteral("测试服务器"),
              "智能体 UI：MCP 服务器行显示名称");
        auto *identity = mcpPage.findChild<QLabel *>(QStringLiteral("agentMcpRowIdentity"));
        check(identity != nullptr && identity->text().contains(QStringLiteral("abcdef123456")),
              "智能体 UI：MCP 行显示可执行文件身份摘要");
        auto *state = mcpPage.findChild<QLabel *>(QStringLiteral("agentMcpRowState"));
        check(state != nullptr && state->text().contains(QStringLiteral("已连接")),
              "智能体 UI：MCP 行显示连接状态与工具数");
        check(mcpPage.findChild<QPushButton *>(QStringLiteral("agentMcpConnect_srv-1")) != nullptr &&
                  mcpPage.findChild<QPushButton *>(QStringLiteral("agentMcpDisconnect_srv-1")) !=
                      nullptr,
              "智能体 UI：MCP 行有连接/断开按钮");
        check(mcpPage.findChild<QPushButton *>(QStringLiteral("agentMcpConnect_srv-1"))
                      ->text()
                      .contains(QStringLiteral("重新连接")),
              "智能体 UI：已连接时按钮写重新连接");
        mcpPage.setServers({});
        QApplication::processEvents();
        check(mcpPage.findChild<QLabel *>(QStringLiteral("agentMcpEmpty"))->isVisible(),
              "智能体 UI：没有服务器时显示空态");
        mcpPage.close();
    }
    {
        AgentSettingsPage settingsPage;
        settingsPage.setWebSearchSummary({QStringLiteral("Exa"), QStringLiteral("Parallel")});
        settingsPage.setDiagnoseCommands(true);
        settingsPage.show();
        QApplication::processEvents();
        {
            auto *summary = settingsPage.findChild<QLabel *>(QStringLiteral("agentWebServicesSummary"));
            check(summary->text() == QStringLiteral("Exa、Parallel"), "搜索服务：设置页按顺序列出已启用的服务",
                  summary->text());
            int asked = 0;
            QObject::connect(&settingsPage, &AgentSettingsPage::webSearchRequested, &settingsPage, [&asked] { ++asked; });
            auto *row = settingsPage.findChild<ClickableSettingsRow *>(QStringLiteral("agentWebServicesRow"));
            QTest::mouseClick(row, Qt::LeftButton, Qt::NoModifier, QPoint(20, row->height() / 2));
            settingsPage.findChild<QPushButton *>(QStringLiteral("agentWebServicesButton"))->click();
            check(asked == 2, "搜索服务：整行和「配置…」都能点进去", QString::number(asked));
            settingsPage.setWebSearchSummary({QStringLiteral("Exa"), QStringLiteral("Parallel"), QStringLiteral("Firecrawl"),
                                              QStringLiteral("Tavily"), QStringLiteral("Brave Search"),
                                              QStringLiteral("SearXNG")});
            check(summary->text().endsWith(QChar(0x2026)) && summary->toolTip().endsWith(QStringLiteral("SearXNG")),
                  "搜索服务：放不下就省略，悬停看全", summary->text());
            settingsPage.setWebSearchSummary({});
            check(summary->text() == QStringLiteral("未启用"), "搜索服务：全部关掉时写「未启用」", summary->text());
        }
        auto *diagnose = settingsPage.findChild<QWidget *>(
            QStringLiteral("agentDiagnoseCommandsToggle"));
        check(diagnose != nullptr, "智能体 UI：设置页有诊断命令开关");
        check(settingsPage.diagnoseCommands(), "智能体 UI：诊断命令开关状态能读回");
        settingsPage.setGameAsk(false);
        auto *gameAsk = settingsPage.findChild<ToggleSwitch *>(QStringLiteral("agentGameAskToggle"));
        check(gameAsk != nullptr && !gameAsk->isChecked() && !settingsPage.gameAsk(),
              "智能体 UI：设置页有「游戏内提问」开关，按存着的值回填");
        if (gameAsk != nullptr) gameAsk->setChecked(true);
        check(settingsPage.gameAsk(), "智能体 UI：「游戏内提问」开关状态能读回");
        settingsPage.close();
    }
    // 「搜索服务」页：存取由这里的假控制器代劳，记下页面发出来的东西。
    {
        using AgentView::WebSearchFailure;
        QList<AgentView::WebSearchService> services{
            {QStringLiteral("exa"), QStringLiteral("Exa"), QStringLiteral("https://exa.example/keys"), false, false, {}},
            {QStringLiteral("parallel"), QStringLiteral("Parallel"), QStringLiteral("https://p.example/keys"), false, false, {}},
            {QStringLiteral("tavily"), QStringLiteral("Tavily"), QStringLiteral("https://tavily.example/keys"), true, false, {}},
            {QStringLiteral("brave"), QStringLiteral("Brave"), QStringLiteral("https://brave.example/keys"), true, true, {}},
            {QStringLiteral("searxng"), QStringLiteral("SearXNG"), {}, true, false, {}}};
        const QString exa = QStringLiteral("exa"), parallel = QStringLiteral("parallel"), tavily = QStringLiteral("tavily"),
                      brave = QStringLiteral("brave"), searxng = QStringLiteral("searxng");
        AgentWebSearchPage web;
        web.resize(820, 700);
        QStringList stored{exa, parallel};
        QStringList keys;
        bool refuse = false;
        const auto update = [&](const QString &id, bool ready, const QString &endpoint) {
            for (AgentView::WebSearchService &service : services) {
                if (service.id != id) continue;
                service.ready = ready;
                service.endpoint = endpoint;
                service.failure = WebSearchFailure::None;
            }
            web.setServices(services, stored);
        };
        QObject::connect(&web, &AgentWebSearchPage::enabledServicesChanged, &web, [&](const QStringList &ids) { stored = ids; });
        QObject::connect(&web, &AgentWebSearchPage::keySubmitted, &web, [&](const QString &id, const QString &key) {
            keys.append(id + QLatin1Char('=') + key);
            if (refuse) web.setProblem(id, QStringLiteral("写入失败"));
            else update(id, !key.isEmpty(), {});
        });
        QObject::connect(&web, &AgentWebSearchPage::endpointSubmitted, &web,
                         [&](const QString &endpoint) { update(searxng, !endpoint.isEmpty(), endpoint); });
        web.setServices(services, stored);
        web.show();
        web.activateWindow();
        QApplication::processEvents();
        const auto part = [&web](const char *name, const QString &id) {
            return web.findChild<QWidget *>(QString::fromLatin1(name) + QLatin1Char('_') + id);
        };
        const auto toggle = [&](const QString &id) { return static_cast<ToggleSwitch *>(part("agentWebToggle", id)); };
        const auto button = [&](const char *name, const QString &id) { return static_cast<QPushButton *>(part(name, id)); };
        const auto edit = [&](const char *name, const QString &id) { return static_cast<QLineEdit *>(part(name, id)); };
        const auto status = [&](const QString &id) { return static_cast<QLabel *>(part("agentWebStatus", id))->text(); };
        const auto order = [&] { return stored.join(QLatin1Char(',')); };
        const auto settle = [] { QTest::qWait(Theme::segmentSlideMs() + 200); };
        auto *enabledGroup = web.findChild<QWidget *>(QStringLiteral("agentWebEnabledGroup"));

        check(status(exa) == QStringLiteral("密钥可选") && status(tavily) == QStringLiteral("需要密钥") &&
                  status(brave) == QStringLiteral("已保存密钥") && status(searxng) == QStringLiteral("需要地址"),
              "搜索服务页：四种状态各写对", status(searxng));
        check(edit("agentWebKeyEdit", tavily)->placeholderText() == QStringLiteral("尚未保存密钥") &&
                  edit("agentWebKeyEdit", exa)->placeholderText() == QStringLiteral("可留空") &&
                  edit("agentWebKeyEdit", brave)->placeholderText() == QStringLiteral("已保存（留空不修改）"),
              "搜索服务页：密钥框的占位文字统一叫「密钥」", edit("agentWebKeyEdit", tavily)->placeholderText());
        check(enabledGroup->isAncestorOf(part("agentWebRow", exa)) && !enabledGroup->isAncestorOf(part("agentWebRow", tavily)) &&
                  button("agentWebMoveUp", exa)->isVisible() && !button("agentWebMoveUp", tavily)->isVisible(),
              "搜索服务页：分成已启用和未启用两组，未启用的没有上移下移");
        check(!button("agentWebMoveUp", exa)->isEnabled() && button("agentWebMoveDown", exa)->isEnabled() &&
                  button("agentWebMoveUp", parallel)->isEnabled() && !button("agentWebMoveDown", parallel)->isEnabled(),
              "搜索服务页：到顶不给上移，到底不给下移");
        button("agentWebMoveDown", exa)->click();
        settle();
        check(order() == QStringLiteral("parallel,exa") &&
                  part("agentWebRow", exa)->y() > part("agentWebRow", parallel)->y(),
              "搜索服务页：下移当场生效，行也换了位置", order());

        toggle(tavily)->click();
        settle();
        auto *key = edit("agentWebKeyEdit", tavily);
        check(!toggle(tavily)->isChecked() && order() == QStringLiteral("parallel,exa") && key->isVisible() && key->hasFocus(),
              "搜索服务页：没密钥时点开关会展开并把光标放进密钥框，不启用", order());
        refuse = true;
        QTest::keyClicks(key, QStringLiteral("tvly-new"));
        QTest::keyClick(key, Qt::Key_Return);
        auto *problem = static_cast<QLabel *>(part("agentWebProblem", tavily));
        check(problem->isVisible() && problem->text() == QStringLiteral("写入失败") && !toggle(tavily)->isChecked() &&
                  key->text() == QStringLiteral("tvly-new"),
              "搜索服务页：密钥存失败时行内说明原因，不启用", problem->text());
        refuse = false;
        QTest::keyClick(key, Qt::Key_Return);
        settle();
        check(order() == QStringLiteral("tavily,parallel,exa") && toggle(tavily)->isChecked() && !problem->isVisible() &&
                  key->text().isEmpty() && status(tavily) == QStringLiteral("已保存密钥"),
              "搜索服务页：存好后自动启用，排到不带密钥的前面，密钥不回显", order());
        toggle(brave)->click();
        settle();
        check(order() == QStringLiteral("tavily,brave,parallel,exa"),
              "搜索服务页：带密钥的插到第一家不带密钥的之前", order());
        toggle(parallel)->click();
        toggle(parallel)->click();
        settle();
        check(order() == QStringLiteral("tavily,brave,exa,parallel"), "搜索服务页：不带密钥的排最后", order());

        // SearXNG 用地址；失焦也算提交。同时只展开一家。
        toggle(searxng)->click();
        settle();
        auto *address = edit("agentWebAddress", searxng);
        check(address->hasFocus() && !key->isVisible(), "搜索服务页：展开另一家时，原来那家收起");
        QTest::keyClicks(address, QStringLiteral("https://searx.example.com"));
        toggle(exa)->setFocus(Qt::TabFocusReason);
        settle();
        check(order() == QStringLiteral("tavily,brave,searxng,exa,parallel") && status(searxng) == QStringLiteral("无需密钥"),
              "搜索服务页：地址失焦即存，存好自动启用", order());

        // 清除密钥：必填的那家随之停用；失败状态用危险色。
        static_cast<ClickableSettingsRow *>(part("agentWebRow", tavily))->clicked();
        button("agentWebClearKey", tavily)->click();
        settle();
        check(keys.constLast() == QStringLiteral("tavily=") && order() == QStringLiteral("brave,searxng,exa,parallel") &&
                  status(tavily) == QStringLiteral("需要密钥"),
              "搜索服务页：清除必填的密钥后，这家移出已启用", order());
        services[3].failure = WebSearchFailure::BadKey;
        services[0].failure = WebSearchFailure::Limited;
        services[4].failure = WebSearchFailure::Unavailable;
        web.setServices(services, stored);
        check(status(brave) == QStringLiteral("密钥无效") && status(exa) == QStringLiteral("额度已用尽或请求过于频繁") &&
                  status(searxng) == QStringLiteral("连接失败") &&
                  part("agentWebStatus", brave)->palette().color(QPalette::WindowText) == Theme::dangerColor(qApp->palette()),
              "搜索服务页：三种失败各写对，用危险色");

        // 键盘：Tab 逐个到行、上移下移、开关；空格与回车都能操作。
        web.reset();
        settle();
        part("agentWebRow", searxng)->setFocus(Qt::TabFocusReason);
        QStringList stops;
        for (int i = 0; i < 4; ++i) {
            stops.append(QApplication::focusWidget() != nullptr ? QApplication::focusWidget()->objectName() : QString());
            QTest::keyClick(QApplication::focusWidget(), Qt::Key_Tab);
        }
        check(stops == QStringList({QStringLiteral("agentWebRow_searxng"), QStringLiteral("agentWebMoveUp_searxng"),
                                    QStringLiteral("agentWebMoveDown_searxng"), QStringLiteral("agentWebToggle_searxng")}),
              "搜索服务页：Tab 依次到行、上移、下移、开关", stops.join(QLatin1Char(' ')));
        QWidget *head = part("agentWebRow", searxng);
        head->setFocus(Qt::TabFocusReason);
        QTest::keyClick(head, Qt::Key_Space);
        settle();
        const bool opened = address->isVisible();
        QTest::keyClick(head, Qt::Key_Return);
        settle();
        check(opened && !address->isVisible(), "搜索服务页：空格、回车都能展开收起");
        button("agentWebMoveUp", searxng)->setFocus(Qt::TabFocusReason);
        QTest::keyClick(button("agentWebMoveUp", searxng), Qt::Key_Return);
        settle();
        check(order() == QStringLiteral("searxng,brave,exa,parallel") && head->hasFocus(),
              "搜索服务页：回车能上移；到顶后焦点留在这一行",
              order() + QLatin1Char('|') + (QApplication::focusWidget() ? QApplication::focusWidget()->objectName() : QString()));
        toggle(searxng)->setFocus(Qt::TabFocusReason);
        QTest::keyClick(toggle(searxng), Qt::Key_Return);
        settle();
        check(order() == QStringLiteral("brave,exa,parallel"), "搜索服务页：开关上按回车也能切换", order());

        for (const QString &id : {brave, exa, parallel}) toggle(id)->click();
        settle();
        check(stored.isEmpty() && web.findChild<QWidget *>(QStringLiteral("agentWebEmptyRow"))->isVisible(),
              "搜索服务页：全部关掉时写明智能体无法联网搜索");
        web.close();
    }
    {
        AgentSettingsPage settingsPage;
        QApplication::processEvents();
        check(settingsPage.findChild<QPushButton *>(QStringLiteral("agentSettingsMcpButton")) !=
                  nullptr,
              "智能体 UI：API 设置页有「MCP 服务器…」入口");
    }
    // 厂商目录：选一家就填好地址、模型下拉有清单、选模型就照目录填上下文上限；
    // 手调参数（上下文/输出/温度/超时）收在「高级」里。
    {
        check(AgentProviderCatalog::validate().isEmpty(),
              "智能体 UI：内置厂商目录自检通过", AgentProviderCatalog::validate().join(QStringLiteral("; ")));
        AgentSettingsPage settingsPage;
        settingsPage.show();
        QApplication::processEvents();
        auto *provider = settingsPage.findChild<QComboBox *>(QStringLiteral("agentProviderCombo"));
        auto *modelCombo = settingsPage.findChild<QComboBox *>(QStringLiteral("agentModelCombo"));
        auto *baseUrl = settingsPage.findChild<QLineEdit *>(QStringLiteral("agentBaseUrlEdit"));
        auto *contextWindow =
            settingsPage.findChild<QSpinBox *>(QStringLiteral("agentContextWindowSpin"));
        auto *modelEdit = settingsPage.findChild<QLineEdit *>(QStringLiteral("agentModelEdit"));
        check(provider != nullptr && modelCombo != nullptr && !modelCombo->isEditable() && modelEdit != nullptr,
              "智能体 UI：模型是不可编辑的下拉，手填另有输入框");
        const int deepseek = provider != nullptr ? provider->findData(QStringLiteral("deepseek")) : -1;
        check(deepseek >= 0 && baseUrl != nullptr, "智能体 UI：厂商下拉里有 DeepSeek");
        if (deepseek >= 0) {
            provider->setCurrentIndex(deepseek);
            QApplication::processEvents();
            check(baseUrl != nullptr && baseUrl->text() == QStringLiteral("https://api.deepseek.com/v1"),
                  "智能体 UI：选厂商自动填接口地址", baseUrl != nullptr ? baseUrl->text() : QString());
            check(modelCombo != nullptr && modelCombo->count() >= 2,
                  "智能体 UI：模型下拉用内置清单兜底",
                  QString::number(modelCombo != nullptr ? modelCombo->count() : -1));
            modelCombo->setCurrentIndex(modelCombo->findData(QStringLiteral("deepseek-reasoner")));
            QApplication::processEvents();
            check(contextWindow != nullptr && contextWindow->value() == 65536,
                  "智能体 UI：选模型按目录填上下文上限",
                  QString::number(contextWindow != nullptr ? contextWindow->value() : -1));
            const AgentView::ProviderDraft draft = settingsPage.profile();
            check(draft.model == QStringLiteral("deepseek-reasoner") &&
                      draft.providerId == QStringLiteral("deepseek"),
                  "智能体 UI：模型与厂商都读得回来", draft.model + QStringLiteral(" / ") + draft.providerId);
        }
        // 手调参数默认收在高级里：那颗框本身在，但展开位是关着的，而四个数字框在它里面。
        auto *advanced = settingsPage.findChild<SettingsParts::ExpandSection *>(
            QStringLiteral("agentAdvancedGroup"));
        check(advanced != nullptr && !advanced->expanded(),
              "智能体 UI：上下文/输出/温度/超时在「高级」里，默认收起");
        bool tuningInsideAdvanced = contextWindow != nullptr && advanced != nullptr;
        for (QWidget *w = contextWindow; tuningInsideAdvanced && w != nullptr;
             w = w->parentWidget()) {
            if (w == advanced) break;
            if (w->parentWidget() == nullptr) tuningInsideAdvanced = false;
        }
        check(tuningInsideAdvanced, "智能体 UI：上下文长度那颗框确实在「高级」里面");
        // 思考强度：目录里会推理的模型才有那三档。
        settingsPage.setAvailableModels({});
        settingsPage.close();
    }
    // #287：接口声明的上下文与输出上限自动顶满；接口没给就回落到内置清单并在说明里写明出处；
    // 本次打开设置页后手改过那两个框，就不再被后到的回包冲掉。
    {
        AgentSettingsPage settingsPage;
        settingsPage.show();
        QApplication::processEvents();
        auto *contextWindow = settingsPage.findChild<QSpinBox *>(QStringLiteral("agentContextWindowSpin"));
        auto *maxOutput = settingsPage.findChild<QSpinBox *>(QStringLiteral("agentMaxOutputSpin"));
        auto *modelInfo = settingsPage.findChild<QLabel *>(QStringLiteral("agentModelInfo"));
        check(contextWindow != nullptr && maxOutput != nullptr && modelInfo != nullptr,
              "智能体 UI：设置页有上下文长度、单次最多输出与模型说明");
        if (contextWindow != nullptr && maxOutput != nullptr && modelInfo != nullptr) {
            AgentView::ProviderDraft draft;
            draft.id = QStringLiteral("default");
            draft.name = QStringLiteral("默认模型服务");
            draft.providerId = QStringLiteral("deepseek");
            draft.baseUrl = QStringLiteral("https://api.deepseek.com");
            draft.model = QStringLiteral("deepseek-flash");
            draft.contextWindow = 65536;
            draft.maxOutput = 4098;
            settingsPage.setProfile(draft, true, QStringLiteral("credential-manager"));
            QApplication::processEvents();
            check(contextWindow->value() == 65536 && maxOutput->value() == 4098,
                  "#287 打开设置页先摆出配置里已有的值",
                  QStringLiteral("%1 / %2").arg(contextWindow->value()).arg(maxOutput->value()));
            settingsPage.setAvailableModels(
                {AgentView::ModelInfo{QStringLiteral("deepseek-flash"), 1048576, 384000}});
            QApplication::processEvents();
            check(contextWindow->value() == 1048576 && maxOutput->value() == 384000,
                  "#287 接口给的上限自动顶满",
                  QStringLiteral("%1 / %2").arg(contextWindow->value()).arg(maxOutput->value()));
            check(modelInfo->text().contains(QStringLiteral("来自接口")),
                  "#287 模型说明写明上限来自接口", modelInfo->text());
            settingsPage.setAvailableModels({AgentView::ModelInfo{QStringLiteral("deepseek-flash")}});
            QApplication::processEvents();
            check(contextWindow->value() == 1048576 && maxOutput->value() == 384000 &&
                      settingsPage.profile().modelLimitsFromInterface,
                  "#301 接口暂时未给上限时保留此前明确提供的值", modelInfo->text());
            contextWindow->setValue(200000);
            settingsPage.setAvailableModels(
                {AgentView::ModelInfo{QStringLiteral("deepseek-flash"), 1048576, 384000}});
            QApplication::processEvents();
            check(contextWindow->value() == 200000 && maxOutput->value() == 384000,
                  "#287 手改过的上下文长度不被回包覆盖", QString::number(contextWindow->value()));
            const auto manualDraft = settingsPage.profile();
            settingsPage.setProfile(manualDraft, true, QStringLiteral("credential-manager"));
            settingsPage.setAvailableModels(
                {AgentView::ModelInfo{QStringLiteral("deepseek-flash"), 1048576, 384000}});
            check(manualDraft.modelLimitsManual && contextWindow->value() == 200000,
                  "#301 重新打开后仍保留手动上限");
            draft.modelLimitsFromInterface = true;
            draft.maxOutput = 8192;
            settingsPage.setProfile(draft, true, QStringLiteral("credential-manager"));
            settingsPage.setModelsError(QStringLiteral("HTTP 503"));
            check(contextWindow->value() == 65536 && maxOutput->value() == 8192 &&
                      modelInfo->text().contains(QStringLiteral("65536")) &&
                      modelInfo->text().contains(QStringLiteral("8192")) &&
                      modelInfo->text().contains(QStringLiteral("来自接口")),
                  "#311 接口暂不可用时说明与已保存的接口上限一致", modelInfo->text());
        }
        settingsPage.close();
    }
    // #311 #291-1/2：第二次回包只声明上下文上限时，「单次最多输出」不许沿用上一次的旧值，
    // 要回落到默认 4096；窗口极小的合法模型（1024）回落的输出上限仍要严格小于窗口；
    // 切回完整声明的模型再顶满。入口只有页面的 setAvailableModels 与模型下拉。
    {
        AgentSettingsPage settingsPage;
        settingsPage.show();
        QApplication::processEvents();
        auto *provider = settingsPage.findChild<QComboBox *>(QStringLiteral("agentProviderCombo"));
        auto *modelCombo = settingsPage.findChild<QComboBox *>(QStringLiteral("agentModelCombo"));
        auto *contextWindow =
            settingsPage.findChild<QSpinBox *>(QStringLiteral("agentContextWindowSpin"));
        auto *maxOutput = settingsPage.findChild<QSpinBox *>(QStringLiteral("agentMaxOutputSpin"));
        auto *modelInfo = settingsPage.findChild<QLabel *>(QStringLiteral("agentModelInfo"));
        check(provider != nullptr && modelCombo != nullptr && contextWindow != nullptr &&
                  maxOutput != nullptr && modelInfo != nullptr,
              "#311 设置页有模型下拉、两个上限框与模型说明");
        if (provider != nullptr && modelCombo != nullptr && contextWindow != nullptr &&
            maxOutput != nullptr && modelInfo != nullptr) {
            // 「自定义」厂商的目录里没有这些模型 id：接口给多少就是多少，走的是接口声明那条路。
            provider->setCurrentIndex(provider->findData(QStringLiteral("custom")));
            QApplication::processEvents();
            const auto pickModel = [modelCombo](const QString &id) {
                modelCombo->setCurrentIndex(modelCombo->findData(id));
                QApplication::processEvents();
            };
            settingsPage.setAvailableModels(
                {AgentView::ModelInfo{QStringLiteral("probe-window-model"), 1048576, 384000},
                 AgentView::ModelInfo{QStringLiteral("tiny-window-model"), 0, 0}});
            QApplication::processEvents();
            pickModel(QStringLiteral("probe-window-model"));
            check(contextWindow->value() == 1048576 && maxOutput->value() == 384000,
                  "#311 下拉选中模型后按接口声明顶满",
                  QStringLiteral("%1 / %2").arg(contextWindow->value()).arg(maxOutput->value()));
            // 第二次回包：同一个模型只声明上下文上限，没给输出上限。
            settingsPage.setAvailableModels(
                {AgentView::ModelInfo{QStringLiteral("probe-window-model"), 65536, 0},
                 AgentView::ModelInfo{QStringLiteral("tiny-window-model"), 0, 0}});
            QApplication::processEvents();
            check(contextWindow->value() == 65536, "#311 只声明上下文时窗口跟着新声明",
                  QString::number(contextWindow->value()));
            check(maxOutput->value() == 4096, "#311 没声明输出上限时回落默认 4096，不沿用旧值",
                  QString::number(maxOutput->value()));
            check(!modelInfo->text().contains(QStringLiteral("384000")),
                  "#311 模型说明里不再写旧的输出上限", modelInfo->text());
            // 极小窗口的合法模型：回落的输出上限必须仍在窗口之内。
            settingsPage.setAvailableModels(
                {AgentView::ModelInfo{QStringLiteral("probe-window-model"), 65536, 32768},
                 AgentView::ModelInfo{QStringLiteral("tiny-window-model"), 1024, 0}});
            QApplication::processEvents();
            pickModel(QStringLiteral("tiny-window-model"));
            check(contextWindow->value() == 1024, "#291 极小窗口的合法模型照样顶满",
                  QString::number(contextWindow->value()));
            check(maxOutput->value() >= 1 && maxOutput->value() < 1024,
                  "#291 窗口极小时回落的输出上限仍严格小于窗口",
                  QString::number(maxOutput->value()));
            pickModel(QStringLiteral("probe-window-model"));
            check(contextWindow->value() == 65536 && maxOutput->value() == 32768,
                  "#291 切回完整声明的模型按声明重新顶满",
                  QStringLiteral("%1 / %2").arg(contextWindow->value()).arg(maxOutput->value()));
        }
        settingsPage.close();
    }
    // #291-3/5：相等与越界的声明按未声明处理 —— 控件不许写进非法区间，说明与「只给了上下文上限」
    // 那条有效声明一模一样；上下文本身越界时整条声明作废（与压根没声明的模型同一表现）。
    {
        AgentSettingsPage settingsPage;
        settingsPage.show();
        QApplication::processEvents();
        auto *provider = settingsPage.findChild<QComboBox *>(QStringLiteral("agentProviderCombo"));
        auto *modelCombo = settingsPage.findChild<QComboBox *>(QStringLiteral("agentModelCombo"));
        auto *contextWindow =
            settingsPage.findChild<QSpinBox *>(QStringLiteral("agentContextWindowSpin"));
        auto *maxOutput = settingsPage.findChild<QSpinBox *>(QStringLiteral("agentMaxOutputSpin"));
        auto *modelInfo = settingsPage.findChild<QLabel *>(QStringLiteral("agentModelInfo"));
        if (provider != nullptr && modelCombo != nullptr && contextWindow != nullptr &&
            maxOutput != nullptr && modelInfo != nullptr) {
            provider->setCurrentIndex(provider->findData(QStringLiteral("custom")));
            QApplication::processEvents();
            const auto pickModel = [modelCombo](const QString &id) {
                modelCombo->setCurrentIndex(modelCombo->findData(id));
                QApplication::processEvents();
            };
            // 基线：同一档上下文、只声明上下文上限的有效声明。
            settingsPage.setAvailableModels(
                {AgentView::ModelInfo{QStringLiteral("wide-window-model"), 65536, 0}});
            QApplication::processEvents();
            pickModel(QStringLiteral("wide-window-model"));
            const QString validNote = modelInfo->text();
            check(modelInfo->isVisible() && !validNote.isEmpty(),
                  "#291 只声明上下文时也有模型说明", validNote);
            const QList<AgentView::ModelInfo> invalidDeclarations = {
                AgentView::ModelInfo{QStringLiteral("equal-max-model"), 65536, 65536},
                AgentView::ModelInfo{QStringLiteral("over-max-model"), 65536, 70000},
                AgentView::ModelInfo{QStringLiteral("huge-max-model"), 65536, 2000000},
            };
            for (const AgentView::ModelInfo &declaration : invalidDeclarations) {
                settingsPage.setAvailableModels({
                    AgentView::ModelInfo{QStringLiteral("wide-window-model"), 65536, 0},
                    declaration});
                QApplication::processEvents();
                pickModel(declaration.id);
                const QString numbers =
                    QStringLiteral("%1 / %2").arg(contextWindow->value()).arg(maxOutput->value());
                check(contextWindow->value() == 65536,
                      QStringLiteral("#291 %1：上下文照有效的那一半声明").arg(declaration.id),
                      numbers);
                check(maxOutput->value() >= 1 && maxOutput->value() < contextWindow->value(),
                      QStringLiteral("#291 %1：输出上限按未声明处理，不进非法区间").arg(declaration.id),
                      numbers);
                check(modelInfo->text() == validNote,
                      QStringLiteral("#291 %1：说明与只声明上下文时一致").arg(declaration.id),
                      modelInfo->text());
            }
            // 上下文本身越界：整条声明作废，表现要和「没给任何声明」的模型一致。
            settingsPage.setAvailableModels(
                {AgentView::ModelInfo{QStringLiteral("wide-window-model"), 65536, 0},
                 AgentView::ModelInfo{QStringLiteral("silent-model"), 0, 0}});
            QApplication::processEvents();
            pickModel(QStringLiteral("silent-model"));
            check(modelInfo->isHidden(), "#291 没给任何声明的未知模型不显示模型说明",
                  modelInfo->text());
            const int untouchedContext = contextWindow->value();
            settingsPage.setAvailableModels(
                {AgentView::ModelInfo{QStringLiteral("wide-window-model"), 65536, 0},
                 AgentView::ModelInfo{QStringLiteral("far-context-model"), 20000000, 0}});
            QApplication::processEvents();
            pickModel(QStringLiteral("far-context-model"));
            check(modelInfo->isHidden(), "#291 上下文越界时整条声明按未声明处理",
                  modelInfo->text());
            check(contextWindow->value() == untouchedContext,
                  "#291 上下文越界时不写控件", QString::number(contextWindow->value()));
        }
        settingsPage.close();
    }
    // #291-4：手调过那两个框之后，后到的新声明不覆盖控件，但模型说明要照新声明刷新。
    {
        AgentSettingsPage settingsPage;
        settingsPage.show();
        QApplication::processEvents();
        auto *provider = settingsPage.findChild<QComboBox *>(QStringLiteral("agentProviderCombo"));
        auto *modelCombo = settingsPage.findChild<QComboBox *>(QStringLiteral("agentModelCombo"));
        auto *contextWindow =
            settingsPage.findChild<QSpinBox *>(QStringLiteral("agentContextWindowSpin"));
        auto *maxOutput = settingsPage.findChild<QSpinBox *>(QStringLiteral("agentMaxOutputSpin"));
        auto *modelInfo = settingsPage.findChild<QLabel *>(QStringLiteral("agentModelInfo"));
        if (provider != nullptr && modelCombo != nullptr && contextWindow != nullptr &&
            maxOutput != nullptr && modelInfo != nullptr) {
            provider->setCurrentIndex(provider->findData(QStringLiteral("custom")));
            QApplication::processEvents();
            settingsPage.setAvailableModels(
                {AgentView::ModelInfo{QStringLiteral("probe-window-model"), 65536, 32768}});
            QApplication::processEvents();
            modelCombo->setCurrentIndex(modelCombo->findData(QStringLiteral("probe-window-model")));
            QApplication::processEvents();
            check(contextWindow->value() == 65536 && maxOutput->value() == 32768,
                  "#291 手调之前先按声明顶满",
                  QStringLiteral("%1 / %2").arg(contextWindow->value()).arg(maxOutput->value()));
            contextWindow->setValue(20000);
            maxOutput->setValue(1000);
            QApplication::processEvents();
            settingsPage.setAvailableModels(
                {AgentView::ModelInfo{QStringLiteral("probe-window-model"), 1048576, 200000}});
            QApplication::processEvents();
            check(contextWindow->value() == 20000 && maxOutput->value() == 1000,
                  "#291 手调过之后新声明不覆盖控件",
                  QStringLiteral("%1 / %2").arg(contextWindow->value()).arg(maxOutput->value()));
            check(modelInfo->text().contains(QStringLiteral("1048576")) &&
                      modelInfo->text().contains(QStringLiteral("200000")),
                  "#291 手调过之后模型说明照新声明刷新", modelInfo->text());
        }
        settingsPage.close();
    }
    // 模型说明是两句拼起来的：句子之间必须有分隔，英文下不能粘连成「).Max output tokens」。
    {
        QTranslator english;
        const bool installed = UiLanguage::loadEnglish(&english) && qApp->installTranslator(&english);
#ifdef WTFML_AGENT_TEST_TRANSLATIONS
        check(installed, "#311 英文回归加载当前构建的翻译资源");
#endif
        {
            AgentSettingsPage settingsPage;
            settingsPage.show();
            QApplication::processEvents();
            auto *provider = settingsPage.findChild<QComboBox *>(QStringLiteral("agentProviderCombo"));
            auto *modelCombo = settingsPage.findChild<QComboBox *>(QStringLiteral("agentModelCombo"));
            auto *modelInfo = settingsPage.findChild<QLabel *>(QStringLiteral("agentModelInfo"));
            if (provider != nullptr && modelCombo != nullptr && modelInfo != nullptr) {
                provider->setCurrentIndex(provider->findData(QStringLiteral("custom")));
                QApplication::processEvents();
                settingsPage.setAvailableModels(
                    {AgentView::ModelInfo{QStringLiteral("deepseek-flash"), 65536, 32768}});
                QApplication::processEvents();
                modelCombo->setCurrentIndex(modelCombo->findData(QStringLiteral("deepseek-flash")));
                QApplication::processEvents();
                const QString note = modelInfo->text();
                const QString windowText = QCoreApplication::translate(
                    "AgentSettingsPage", "上下文上限 %1 token（来自接口），支持思考强度。").arg(65536);
                const QString outputText = QCoreApplication::translate(
                    "AgentSettingsPage", "单次输出上限 %1 token。").arg(32768);
                check((!installed || windowText.startsWith(QLatin1String("Context limit"))) &&
                          note == windowText + QLatin1Char(' ') + outputText,
                      "#311 模型说明的两句译文以空格分隔", note);
            }
            settingsPage.close();
        }
        if (installed) qApp->removeTranslator(&english);
    }
    // #456：删掉「连接」段，本机 / 云端按地址推断；地址与密钥齐了防抖后自动拉模型列表；
    // 拉到的列表进下拉、失败按错误显示原因；手填是次要入口。
    {
        AgentSettingsPage settingsPage;
        settingsPage.show();
        QApplication::processEvents();
        check(settingsPage.findChild<QWidget *>(QStringLiteral("agentDeploymentCombo")) == nullptr &&
                  settingsPage.findChild<QWidget *>(QStringLiteral("agentLocalHttpCheck")) == nullptr,
              "#456 设置页不再有服务位置和允许本机 HTTP");
        bool mentionsConnection = false;
        for (QLabel *label : settingsPage.findChildren<QLabel *>()) {
            mentionsConnection = mentionsConnection || label->text().contains(QStringLiteral("仅在本机处理")) ||
                                 label->text() == QStringLiteral("连接");
        }
        check(!mentionsConnection, "#456 「连接」段与本机 / 云端说明都已删除");
        check(AgentProviderCatalog::isLocalBaseUrl(QStringLiteral("http://127.0.0.1:3425/v1")) &&
                  AgentProviderCatalog::isLocalBaseUrl(QStringLiteral("http://localhost:1234/v1")) &&
                  AgentProviderCatalog::isLocalBaseUrl(QStringLiteral("http://[::1]:8080/v1")) &&
                  AgentProviderCatalog::isLocalBaseUrl(QStringLiteral("http://192.168.1.5/v1")) &&
                  AgentProviderCatalog::isLocalBaseUrl(QStringLiteral("http://100.98.117.121:3425/v1")) &&
                  !AgentProviderCatalog::isLocalBaseUrl(QStringLiteral("https://api.example.com/v1")),
              "#594 本机与局域网地址判为本机，其余判为云端");
        {
            struct UrlExpectation {
                const char *url;
                bool expectedValid;
                bool expectedLocal;
            };
            const UrlExpectation cases[] = {
                {"http://127.0.0.1:3425/v1", true, true},
                {"http://localhost:1234/v1", true, true},
                {"http://[::1]:8080/v1", true, true},
                {"http://10.0.0.2:8080/v1", true, true},
                {"http://172.16.5.1:8080/v1", true, true},
                {"http://192.168.1.5:3425/v1", true, true},
                {"http://100.98.117.121:3425/v1", true, true},
                {"http://169.254.1.1:8080/v1", true, true},
                {"http://[fd00::1]:8080/v1", true, true},
                {"http://[fe80::1]:8080/v1", true, true},
                {"http://nas:8080/v1", true, true},
                {"http://nas.local:8080/v1", true, true},
                {"http://router.lan:8080/v1", true, true},
                {"http://srv.home.arpa:8080/v1", true, true},
                {"http://host.internal:8080/v1", true, true},
                {"http://box.ts.net:8080/v1", true, true},
                {"https://192.168.1.5:3425/v1", true, true},
                {"http://172.32.0.1:8080/v1", false, false},
                {"http://100.128.0.1:8080/v1", false, false},
                {"http://8.8.8.8/v1", false, false},
                {"http://[2606:4700::1111]:8080/v1", false, false},
                {"http://api.example.com/v1", false, false},
                {"https://api.example.com/v1", true, false},
                {"https://user:pass@127.0.0.1/v1", false, false},
                {"http://127.0.0.1/v1?x=1", false, false},
                {"http://127.0.0.1/v1#frag", false, false},
            };
            bool allMatch = true;
            QString mismatch;
            for (const UrlExpectation &entry : cases) {
                const QString url = QString::fromUtf8(entry.url);
                bool adapterLocal = false;
                const bool adapterValid = AgentProviderAdapters::validateBaseUrl(url, &adapterLocal);
                const bool catalogLocal = AgentProviderCatalog::isLocalBaseUrl(url);
                if (adapterValid != entry.expectedValid || adapterLocal != entry.expectedLocal ||
                    catalogLocal != adapterLocal) {
                    allMatch = false;
                    mismatch = QStringLiteral("%1 (valid=%2/%3, adapterLocal=%4/%5, catalogLocal=%6)")
                                   .arg(url)
                                   .arg(adapterValid)
                                   .arg(entry.expectedValid)
                                   .arg(adapterLocal)
                                   .arg(entry.expectedLocal)
                                   .arg(catalogLocal);
                    break;
                }
            }
            check(allMatch, "#594 ui/AgentProviderCatalog 与 AgentProviderAdapters 对同一 URL 表判定一致",
                  mismatch);
        }
        if (auto *authCombo = settingsPage.findChild<QComboBox *>(QStringLiteral("agentAuthModeCombo"))) {
            const int noneIdx = authCombo->findData(QStringLiteral("none"));
            check(noneIdx >= 0 && authCombo->itemText(noneIdx) == QStringLiteral("不认证（仅本机或局域网）"),
                  "#594 认证方式下拉项显示「不认证（仅本机或局域网）」");
        }

        auto *provider = settingsPage.findChild<QComboBox *>(QStringLiteral("agentProviderCombo"));
        auto *baseUrl = settingsPage.findChild<QLineEdit *>(QStringLiteral("agentBaseUrlEdit"));
        auto *keyEdit = settingsPage.findChild<QLineEdit *>(QStringLiteral("agentApiKeyEdit"));
        auto *modelCombo = settingsPage.findChild<QComboBox *>(QStringLiteral("agentModelCombo"));
        auto *modelEdit = settingsPage.findChild<QLineEdit *>(QStringLiteral("agentModelEdit"));
        auto *manual = settingsPage.findChild<QPushButton *>(QStringLiteral("agentManualModelButton"));
        auto *note = settingsPage.findChild<QLabel *>(QStringLiteral("agentModelListNote"));
        int requests = 0;
        QObject::connect(&settingsPage, &AgentSettingsPage::modelsRequested, &settingsPage, [&requests] { ++requests; });
        const auto settle = [] {
            QElapsedTimer clock;
            clock.start();
            while (clock.elapsed() < 900) {
                QApplication::processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(10);
            }
        };
        if (provider != nullptr) provider->setCurrentIndex(provider->findData(QStringLiteral("custom")));
        settle();
        requests = 0;
        if (baseUrl != nullptr && keyEdit != nullptr) {
            // 本机地址：没有密钥也拉；连改几次只拉一次。
            baseUrl->setText(QStringLiteral("http://127.0.0.1:3"));
            baseUrl->setText(QStringLiteral("http://127.0.0.1:34"));
            baseUrl->setText(QStringLiteral("http://127.0.0.1:3425/v1"));
            QApplication::processEvents();
            check(requests == 0, "#456 改地址不立即拉取");
            settle();
            check(requests == 1, "#456 本机地址停手后只自动拉一次", QString::number(requests));
            // 云端 https 地址：没密钥不拉，填了密钥再拉。
            requests = 0;
            baseUrl->setText(QStringLiteral("https://api.example.com/v1"));
            settle();
            check(requests == 0, "#456 云端地址没密钥不自动拉", QString::number(requests));
            keyEdit->setText(QStringLiteral("sk-test"));
            settle();
            check(requests == 1, "#456 云端地址填了密钥后自动拉", QString::number(requests));
            // 远程 http：地址不合法，不拉。
            requests = 0;
            baseUrl->setText(QStringLiteral("http://api.example.com/v1"));
            settle();
            check(requests == 0, "#456 远程 http 地址不自动拉", QString::number(requests));
            keyEdit->clear();
        }
        const AgentView::ProviderDraft localDraft = [&] {
            if (baseUrl != nullptr) baseUrl->setText(QStringLiteral("http://127.0.0.1:3425/v1"));
            return settingsPage.profile();
        }();
        check(localDraft.baseUrl == QStringLiteral("http://127.0.0.1:3425/v1"), "#456 草稿带回接口地址");

        if (modelCombo != nullptr && modelEdit != nullptr && manual != nullptr && note != nullptr) {
            settingsPage.setAvailableModels({AgentView::ModelInfo{QStringLiteral("group/ds")},
                                             AgentView::ModelInfo{QStringLiteral("gpt-test")}});
            check(modelCombo->count() == 2 && !modelCombo->isHidden() && modelEdit->isHidden(),
                  "#456 拉到的模型填进下拉，下拉在前、输入框收起", QString::number(modelCombo->count()));
            check(note->text() == QStringLiteral("已获取 2 个模型。") && !note->isHidden(), "#456 写明拉到几个",
                  note->text());
            modelCombo->setCurrentIndex(1);
            check(settingsPage.profile().model == QStringLiteral("gpt-test"), "#456 选中项就是模型 id");
            manual->click();
            check(!modelEdit->isHidden() && modelCombo->isHidden() && modelEdit->text() == QStringLiteral("gpt-test"),
                  "#456 「手动填写」换成输入框并带上当前 id");
            modelEdit->setText(QStringLiteral("my-own-model"));
            check(settingsPage.profile().model == QStringLiteral("my-own-model"), "#456 手填的 id 生效");
            manual->click();
            check(modelEdit->isHidden() && modelCombo->currentIndex() == -1 &&
                      settingsPage.profile().model.isEmpty(),
                  "#456 回到列表：手填的 id 不在列表里就是未选");
            modelCombo->setCurrentIndex(0);
            {
                // 「获取失败」变「获取到」：说明那一行一帧都不许变矮，下面的密钥框不跳（A7）。
                class Track final : public QObject {
                public:
                    QSet<int> heights;
                protected:
                    bool eventFilter(QObject *watched, QEvent *event) override {
                        if (event->type() == QEvent::Resize) heights.insert(static_cast<QWidget *>(watched)->height());
                        return false;
                    }
                } track;
                settingsPage.show();
                settingsPage.setModelsError(QStringLiteral("无法连接到服务器，请检查接口地址与网络后重试；也可以手动填写模型 ID。"));
                settle();
                const int tall = note->height(), keyAt = keyEdit->mapTo(&settingsPage, QPoint()).y();
                note->installEventFilter(&track);
                QSet<int> keys;
                settingsPage.setAvailableModels({AgentView::ModelInfo{QStringLiteral("group/ds")},
                                                 AgentView::ModelInfo{QStringLiteral("gpt-test")}});
                for (int i = 0; i < 30; ++i) {
                    settingsPage.grab();
                    keys.insert(keyEdit->mapTo(&settingsPage, QPoint()).y());
                    QApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
                    QApplication::processEvents(QEventLoop::AllEvents, 5);
                }
                note->removeEventFilter(&track);
                QStringList seen;
                for (const int h : std::as_const(track.heights)) seen << QString::number(h);
                for (const int y : std::as_const(keys)) seen << QStringLiteral("y%1").arg(y);
                check(note->height() == tall && (track.heights - QSet<int>{tall}).isEmpty() && keys == QSet<int>{keyAt},
                      "设置页：获取失败变获取到，说明那一行的高度不变、密钥框不跳",
                      QStringLiteral("%1 / %2：%3").arg(tall).arg(keyAt).arg(seen.join(QLatin1Char(' '))));
                modelCombo->setCurrentIndex(0);
            }
            settingsPage.setModelsError(QStringLiteral("接口返回 401：密钥无效或未填写。"));
            check(note->text() == QStringLiteral("未能获取模型列表。接口返回 401：密钥无效或未填写。"),
                  "#456 失败时按错误写明原因", note->text());
            check(note->property(Theme::textRolePropertyName().toUtf8().constData()).isNull() &&
                      note->palette().color(QPalette::WindowText) == Theme::dangerColor(settingsPage.palette()),
                  "#456 失败说明用危险色，不是次级说明字");
            check(!modelEdit->isHidden() && modelEdit->text() == QStringLiteral("group/ds") && manual->isHidden(),
                  "#456 无内置清单时退到手填并保住已选 id，不给「从列表选择」");
            settingsPage.setModelsNote(QStringLiteral("正在获取模型列表…"));
            check(!note->property(Theme::textRolePropertyName().toUtf8().constData()).isNull(),
                  "#456 普通状态恢复次级说明字");
        }
        // 有内置清单的厂商：失败后显示内置清单。
        if (provider != nullptr && note != nullptr && modelCombo != nullptr) {
            provider->setCurrentIndex(provider->findData(QStringLiteral("deepseek")));
            settingsPage.setModelsError(QStringLiteral("接口返回 500。"));
            check(modelCombo->count() >= 2 && note->text().endsWith(QStringLiteral("已显示内置清单。")),
                  "#456 有内置清单的厂商失败后回落内置清单", note->text());
        }
        settingsPage.close();
    }
    // #389：换厂商后一定去接口拉最新模型列表（地址没变时 textChanged 不响，原来会漏拉）；
    // 接口没列出来的当前模型不从下拉里消失；接口给的显示名用在下拉标签上；接口声明的收图能力读得出来。
    {
        AgentSettingsPage settingsPage;
        settingsPage.show();
        QApplication::processEvents();
        auto *provider = settingsPage.findChild<QComboBox *>(QStringLiteral("agentProviderCombo"));
        auto *modelCombo = settingsPage.findChild<QComboBox *>(QStringLiteral("agentModelCombo"));
        auto *baseUrl = settingsPage.findChild<QLineEdit *>(QStringLiteral("agentBaseUrlEdit"));
        int requests = 0;
        QObject::connect(&settingsPage, &AgentSettingsPage::modelsRequested, &settingsPage,
                         [&requests] { ++requests; });
        const auto settle = [] {
            QElapsedTimer clock;
            clock.start();
            while (clock.elapsed() < 900) {
                QApplication::processEvents(QEventLoop::AllEvents, 20);
                QThread::msleep(10);
            }
        };
        if (baseUrl != nullptr) baseUrl->setText(QStringLiteral("http://127.0.0.1:3425/v1"));
        settle();
        // 换厂商但地址没变（「自定义」不改地址）：也要去拉一次最新的列表。
        requests = 0;
        if (provider != nullptr) provider->setCurrentIndex(provider->findData(QStringLiteral("custom")));
        settle();
        check(requests == 1, "#389 换厂商后一定去拉最新模型列表（地址没变也拉）",
              QString::number(requests));
        if (modelCombo != nullptr) {
            settingsPage.setAvailableModels({AgentView::ModelInfo{QStringLiteral("m-a")},
                                             AgentView::ModelInfo{QStringLiteral("m-b")}});
            QApplication::processEvents();
            modelCombo->setCurrentIndex(modelCombo->findData(QStringLiteral("m-b")));
            QApplication::processEvents();
            settingsPage.setAvailableModels({AgentView::ModelInfo{QStringLiteral("m-a")}});
            QApplication::processEvents();
            check(modelCombo->findData(QStringLiteral("m-b")) >= 0 &&
                      settingsPage.profile().model == QStringLiteral("m-b"),
                  "#389 接口没列出的当前模型仍留在下拉里，不会因为一次刷新而消失",
                  settingsPage.profile().model);
            AgentView::ModelInfo named;
            named.id = QStringLiteral("named-model");
            named.name = QStringLiteral("显示名");  // i18n-ignore
            named.supportsImages = true;
            modelCombo->setCurrentIndex(-1);  // 先取消选中：不然上一条「当前模型」会被补进新列表
            QApplication::processEvents();
            settingsPage.setAvailableModels({named});
            QApplication::processEvents();
            check(modelCombo->count() == 1 &&
                      modelCombo->itemText(0).contains(QStringLiteral("显示名")) &&  // i18n-ignore
                      settingsPage.declaredImageSupport(QStringLiteral("named-model")) ==
                          std::optional<bool>(true) &&
                      !settingsPage.declaredImageSupport(QStringLiteral("m-a")).has_value(),
                  "#389 接口给的显示名与收图声明都读得出来",
                  modelCombo->count() == 1 ? modelCombo->itemText(0) : QString());
        }
        settingsPage.close();
    }
    // #12：模型名在手动填写框里逐字打进去，一个字都不能丢。启动器这一侧本来就没有会改写输入的
    // 路径；这条守住它，真机重测时再用真键盘敲一次。
    {
        AgentSettingsPage settingsPage;
        settingsPage.show();
        QApplication::processEvents();
        auto *provider = settingsPage.findChild<QComboBox *>(QStringLiteral("agentProviderCombo"));
        auto *manual = settingsPage.findChild<QPushButton *>(QStringLiteral("agentManualModelButton"));
        auto *modelEdit = settingsPage.findChild<QLineEdit *>(QStringLiteral("agentModelEdit"));
        check(provider != nullptr && manual != nullptr && modelEdit != nullptr,
              "#12 设置页里有厂商下拉、手填入口与模型框");
        if (provider != nullptr) {
            const int custom = provider->findData(QStringLiteral("custom"));
            check(custom >= 0, "#12 厂商下拉里有「自定义」");
            if (custom >= 0) provider->setCurrentIndex(custom);
        }
        QApplication::processEvents();
        if (manual != nullptr && !manual->isHidden()) manual->click();
        QApplication::processEvents();
        const QString typed = QStringLiteral("commandcode/deepseek/deepseek-v4.1-flash");
        if (modelEdit != nullptr) {
            modelEdit->setFocus();
            modelEdit->clear();
            QTest::keyClicks(modelEdit, typed);
            QApplication::processEvents();
            check(modelEdit->text() == typed, "#12 模型名逐字打进去，一字不差", modelEdit->text());
            // 打字中间拉了一次模型列表：手填的文字不能因此被改写。
            settingsPage.setAvailableModels({AgentView::ModelInfo{QStringLiteral("gpt-test")}});
            QApplication::processEvents();
            check(modelEdit->text() == typed, "#12 中途刷新可选模型后仍然一字不差",
                  modelEdit->text());
        }
        settingsPage.close();
    }
    {
        // 输入框底栏的「思考」胶囊：支持推理的模型给多档，不支持就只有"不发送"（收起）。
        page->setReasoningLevels({{QString(), QStringLiteral("不发送")},
                                  {QStringLiteral("low"), QStringLiteral("低")},
                                  {QStringLiteral("medium"), QStringLiteral("中")},
                                  {QStringLiteral("high"), QStringLiteral("高")}},
                                 QStringLiteral("medium"));
        QApplication::processEvents();
        auto *chip = page->findChild<QPushButton *>(QStringLiteral("agentReasoningChip"));
        auto *value = page->findChild<QLabel *>(QStringLiteral("agentReasoningValue"));
        check(chip != nullptr && !chip->isHidden() && value != nullptr &&
                  value->text() == QStringLiteral("思考：中") &&
                  page->reasoningLevel() == QStringLiteral("medium"),
              "智能体 UI：思考胶囊显示当前档位", value != nullptr ? value->text() : QString());
        QString chosen;
        QObject::connect(page, &AgentPage::reasoningLevelChosen, page,
                         [&chosen](const QString &level) { chosen = level; });
        if (chip != nullptr) chip->click();
        QApplication::processEvents();
        QWidget *menu = page->reasoningMenu();
        const auto row = [&menu](const char *name) {
            return menu != nullptr ? menu->findChild<QPushButton *>(QString::fromLatin1(name)) : nullptr;
        };
        check(menu != nullptr && menu->isVisible() && row("agentReasoningOption_") != nullptr &&
                  row("agentReasoningOption_low") != nullptr && row("agentReasoningOption_high") != nullptr &&
                  row("agentReasoningOption_medium") != nullptr &&
                  row("agentReasoningOption_medium")->property("on").toBool() && chosen.isEmpty(),
              "智能体 UI：点思考胶囊展开全部档位、当前档高亮，不直接换档");
        if (auto *high = row("agentReasoningOption_high")) high->click();
        QApplication::processEvents();
        check(chosen == QStringLiteral("high") && page->reasoningLevel() == QStringLiteral("high") &&
                  value != nullptr && value->text() == QStringLiteral("思考：高"),
              "智能体 UI：选中档位后更新胶囊并发出信号", chosen);
        if (chip != nullptr) {
            QKeyEvent enterKey(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
            QApplication::sendEvent(chip, &enterKey);
            QApplication::processEvents();
        }
        check(page->reasoningMenu() != nullptr && page->reasoningMenu()->isVisible(),
              "智能体 UI：思考胶囊按回车打开菜单");
        if (page->reasoningMenu() != nullptr) page->reasoningMenu()->close();
        QApplication::processEvents();

        // 底栏排布：权限档右边同高；放不下时先收按键提示，胶囊不压缩。
        // 宿主不带布局：AgentPage 自己当顶层窗口时，最小宽度会被顶到含提示的宽度，缩不下去。
        {
            QWidget host;
            host.resize(1100, 600);
            AgentPage bar(&host);
            bar.setConfigured(true);
            bar.setReasoningLevels({{QString(), QStringLiteral("不发送")}, {QStringLiteral("high"), QStringLiteral("高")}},
                                   QStringLiteral("high"));
            bar.setStrictEgressHint(true);
            bar.resize(1100, 600);
            host.show();
            QApplication::processEvents();
            auto *thinking = bar.findChild<QPushButton *>(QStringLiteral("agentReasoningChip"));
            auto *permission = bar.findChild<QPushButton *>(QStringLiteral("agentPermissionButton"));
            auto *hint = bar.findChild<QLabel *>(QStringLiteral("agentComposerHint"));
            const bool found = thinking != nullptr && permission != nullptr && hint != nullptr;
            check(found && thinking->parentWidget() == permission->parentWidget() &&
                      thinking->x() >= permission->x() + permission->width() &&
                      thinking->height() == permission->height(),
                  "智能体 UI：思考胶囊在输入框底栏、权限档右边、同高");
            check(found && !hint->isHidden(), "智能体 UI：底栏放得下时露出按键提示");
            bar.resize(560, 600);
            QApplication::processEvents();
            check(found && hint->isHidden(), "智能体 UI：底栏放不下时先收按键提示");
            check(found && thinking->width() >= thinking->layout()->sizeHint().width() &&
                      permission->width() >= permission->layout()->sizeHint().width(),
                  "智能体 UI：放不下时两颗胶囊不压缩、文字完整",
                  found ? QStringLiteral("perm=%1 reasoning=%2").arg(permission->width()).arg(thinking->width())
                        : QString());
            auto *strict = bar.findChild<QPushButton *>(QStringLiteral("agentStrictEgressChip"));
            const int thinkingX = found ? thinking->x() : -1;
            bar.setReasoningLevels({{QString(), QStringLiteral("不发送")}}, QString());
            QApplication::processEvents();
            check(found && strict != nullptr && strict->x() == thinkingX,
                  "智能体 UI：思考胶囊收起时它的间距一起收起",
                  strict != nullptr ? QStringLiteral("strict=%1 thinking=%2").arg(strict->x()).arg(thinkingX)
                                    : QString());
        }
        page->setReasoningLevels({{QString(), QStringLiteral("不发送")}}, QString());
        QApplication::processEvents();
        check(chip != nullptr && chip->isHidden(),
              "智能体 UI：模型不支持推理时这颗胶囊收起");
    }
    {
        AgentSettingsPage settingsPage;
        QApplication::processEvents();
        check(settingsPage.findChild<QPushButton *>(QStringLiteral("agentSettingsMcpButton")) !=
                  nullptr,
              "智能体 UI：API 设置页有「MCP 服务器…」入口");
    }

    page->showApproval(approval);
    QApplication::processEvents();
    auto *approvalCard = page->findChild<AgentApprovalCard *>();
    check(approvalCard != nullptr && approvalCard->approvalId() == QStringLiteral("a1"),
          "智能体 UI：审批卡显示当前请求");
    check(approvalCard != nullptr &&
              approvalCard->findChild<QPushButton *>(QStringLiteral("agentApprovalAllow")) != nullptr &&
              approvalCard->findChild<QPushButton *>(QStringLiteral("agentApprovalDeny")) != nullptr,
          "智能体 UI：审批卡有允许/拒绝");
    auto *sessionAllow =
        approvalCard != nullptr
            ? approvalCard->findChild<QPushButton *>(QStringLiteral("agentApprovalSessionAllow"))
            : nullptr;
    check(sessionAllow != nullptr && !sessionAllow->isVisible(),
          "智能体 UI：Stage 1B 不提供本会话目录放行");
    auto *approvalPreview = approvalCard != nullptr
                                ? approvalCard->findChild<QPlainTextEdit *>(
                                      QStringLiteral("agentEgressPreviewCard"))
                                : nullptr;
    check(approvalPreview != nullptr &&
              approvalPreview->toPlainText().contains(QStringLiteral("new")),
          "智能体 UI：审批卡显示 diff/预览");
    check(approvalPreview != nullptr &&
              approvalPreview->verticalScrollBarPolicy() == Qt::ScrollBarAlwaysOff &&
              !approvalPreview->verticalScrollBar()->isVisible(),
          "智能体 UI（#136）：审批卡预览关闭自身竖滑条");
    auto *shortToggle = approvalCard != nullptr
                            ? approvalCard->findChild<QPushButton *>(
                                  QStringLiteral("agentApprovalPreviewToggle"))
                            : nullptr;
    check(shortToggle != nullptr && !shortToggle->isVisible(),
          "智能体 UI（#136）：短审批卡不显示「展开全文」");

    // 审批卡上写明「为什么还要人工确认」：策略回退到逐次确认的原因（严格外发等）。
    {
        QJsonObject reasonApproval = approval;
        reasonApproval.insert(QStringLiteral("approvalId"), QStringLiteral("a-reason"));
        reasonApproval.insert(QStringLiteral("autoSafeReason"),
                              QStringLiteral("严格外发模式已开启，此操作需逐次确认。"));
        page->showApproval(reasonApproval);
        for (int i = 0; i < 3; ++i) QApplication::processEvents();
        auto *reasonCard = page->findChild<AgentApprovalCard *>();
        auto *reasonLabel = reasonCard != nullptr
                                ? reasonCard->findChild<QLabel *>(
                                      QStringLiteral("agentApprovalReason"))
                                : nullptr;
        check(reasonLabel != nullptr && reasonLabel->isVisible() &&
                  reasonLabel->text().contains(QStringLiteral("严格外发")),
              "智能体 UI：审批卡显示逐次确认的原因",
              reasonLabel != nullptr ? reasonLabel->text() : QString());
        // 外发行已经显示了同一句话时不再重复画一遍。
        QJsonObject dupApproval = approval;
        dupApproval.insert(QStringLiteral("approvalId"), QStringLiteral("a-dup-reason"));
        const QString sameReason = QStringLiteral("严格模式：日志、崩溃报告与 artifact 需逐次确认。");
        dupApproval.insert(QStringLiteral("egress"),
                           QJsonObject{{QStringLiteral("kind"), QStringLiteral("log")},
                                       {QStringLiteral("decision"), QStringLiteral("confirm")},
                                       {QStringLiteral("reason"), sameReason}});
        dupApproval.insert(QStringLiteral("autoSafeReason"), sameReason);
        page->showApproval(dupApproval);
        for (int i = 0; i < 3; ++i) QApplication::processEvents();
        auto *dupCard = page->findChild<AgentApprovalCard *>();
        auto *dupEgress = dupCard != nullptr
                              ? dupCard->findChild<QLabel *>(QStringLiteral("agentApprovalEgress"))
                              : nullptr;
        auto *dupReason = dupCard != nullptr
                              ? dupCard->findChild<QLabel *>(QStringLiteral("agentApprovalReason"))
                              : nullptr;
        check(dupEgress != nullptr && dupEgress->isVisible() &&
                  dupReason != nullptr && !dupReason->isVisible(),
              "智能体 UI：外发行与拦截原因相同时不重复显示两行");
        // 换回没有拦截原因的那一张：那一行要收起来。
        page->showApproval(approval);
        for (int i = 0; i < 3; ++i) QApplication::processEvents();
        auto *plainCard = page->findChild<AgentApprovalCard *>();
        auto *plainReason = plainCard != nullptr
                                ? plainCard->findChild<QLabel *>(
                                      QStringLiteral("agentApprovalReason"))
                                : nullptr;
        check(plainReason != nullptr && !plainReason->isVisible(),
              "智能体 UI：没有拦截原因时不显示那一行");
    }

    // 严格外发与权限档正交：开着时输入框旁亮一颗胶囊，点它发「关掉严格外发」的信号。
    {
        auto *strictChip = page->findChild<QPushButton *>(QStringLiteral("agentStrictEgressChip"));
        check(strictChip != nullptr && !strictChip->isVisible(),
              "智能体 UI：默认不显示严格外发胶囊");
        page->setStrictEgressHint(true);
        QApplication::processEvents();
        check(strictChip != nullptr && strictChip->isVisible(),
              "智能体 UI：严格外发开着时亮出胶囊");
        bool requested = false;
        QObject::connect(page, &AgentPage::strictEgressDisableRequested, page,
                         [&requested] { requested = true; });
        if (strictChip != nullptr) strictChip->click();
        QApplication::processEvents();
        check(requested, "智能体 UI：点胶囊请求关掉严格外发");
        page->setStrictEgressHint(false);
        QApplication::processEvents();
        check(strictChip != nullptr && !strictChip->isVisible(),
              "智能体 UI：关掉后胶囊收起");
    }

    // 长审批卡（> 8 行）：默认收起到 8 行高、无内部滑条、点击/键盘可展开全文与收起。
    {
        QStringList diffLines;
        for (int i = 1; i <= 22; ++i) {
            diffLines << QStringLiteral("+ option_%1 = value_%1").arg(i);
        }
        QJsonObject longApproval = approval;
        longApproval.insert(QStringLiteral("approvalId"), QStringLiteral("a-long"));
        longApproval.insert(QStringLiteral("diff"), diffLines.join(QLatin1Char('\n')));
        page->showApproval(longApproval);
        for (int i = 0; i < 4; ++i) QApplication::processEvents();
        auto *longCard = page->findChild<AgentApprovalCard *>();
        auto *longPreview = longCard != nullptr
                                ? longCard->findChild<QPlainTextEdit *>(
                                      QStringLiteral("agentEgressPreviewCard"))
                                : nullptr;
        auto *toggle = longCard != nullptr
                           ? longCard->findChild<QPushButton *>(
                                 QStringLiteral("agentApprovalPreviewToggle"))
                           : nullptr;
        check(longPreview != nullptr && toggle != nullptr && toggle->isVisible() &&
                  toggle->text() == QStringLiteral("展开全文"),
              "智能体 UI（#136）：超 8 行审批卡显示「展开全文」",
              toggle != nullptr ? toggle->text() : QStringLiteral("无"));
        check(longPreview != nullptr && !longPreview->verticalScrollBar()->isVisible(),
              "智能体 UI（#136）：超长审批卡收起态无内部竖滑条");
        const int collapsedHeight = longPreview != nullptr ? longPreview->height() : 0;
        if (toggle != nullptr) {
            toggle->click();
            for (int i = 0; i < 4; ++i) QApplication::processEvents();
        }
        const int expandedHeight = longPreview != nullptr ? longPreview->height() : 0;
        check(toggle != nullptr && toggle->text() == QStringLiteral("收起") &&
                  expandedHeight > collapsedHeight &&
                  longPreview != nullptr && !longPreview->verticalScrollBar()->isVisible(),
              "智能体 UI（#136）：点「展开全文」撑开全文并切换为「收起」、仍无内部滑条",
              QStringLiteral("collapsed=%1 expanded=%2 text=%3")
                  .arg(collapsedHeight)
                  .arg(expandedHeight)
                  .arg(toggle != nullptr ? toggle->text() : QStringLiteral("无")));
        if (toggle != nullptr) {
            QKeyEvent enterKey(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
            QApplication::sendEvent(toggle, &enterKey);
            for (int i = 0; i < 4; ++i) QApplication::processEvents();
        }
        check(toggle != nullptr && toggle->text() == QStringLiteral("展开全文") &&
                  longPreview != nullptr && longPreview->height() == collapsedHeight,
              "智能体 UI（#136）：回车可收起回 8 行高",
              QStringLiteral("height=%1 collapsed=%2")
                  .arg(longPreview != nullptr ? longPreview->height() : -1)
                  .arg(collapsedHeight));
    }
    page->hideApproval();
    QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    check(page->findChild<AgentApprovalCard *>() == nullptr, "智能体 UI：审批卡可收起");

    // 计划卡（#209）：按 plan.steps 一步一行，预览框收起；参数写成「键: 值」，
    // confirmEachTime 为真的那一步标「执行时单独确认」，其余不标。
    {
        AgentApprovalCard planCard;
        const auto step = [](const char *tool, const char *reason, const QJsonObject &arguments) {
            return QJsonObject{{QStringLiteral("tool"), QString::fromLatin1(tool)},
                               {QStringLiteral("reason"), QString::fromUtf8(reason)},
                               {QStringLiteral("arguments"), arguments}};
        };
        planCard.setRequest(QJsonObject{
            {QStringLiteral("approvalId"), QStringLiteral("plan1")},
            {QStringLiteral("displayName"), QStringLiteral("修复计划")},
            {QStringLiteral("target"), QStringLiteral("机械动力")},
            {QStringLiteral("egress"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("workflow-plan")},
                         {QStringLiteral("reason"), QStringLiteral("计划不含文件内容")}}},
            {QStringLiteral("preview"), QStringLiteral("目标：修复\n1. fs.write — 改配置")},
            {QStringLiteral("plan"),
             QJsonObject{
                 {QStringLiteral("steps"),
                  QJsonArray{
                      step("fs.write", "<b>改</b>配置",
                           {{QStringLiteral("path"), QStringLiteral("config/a.toml")}}),
                      step("loader.install", "装加载器",
                           {{QStringLiteral("loader"), QStringLiteral("fabric")}}),
                      step("mods.setEnabled", "禁用", {{QStringLiteral("enabled"), false}})}}}},
            {QStringLiteral("confirmEachTime"), QJsonArray{false, true, false}}});
        auto *preview = planCard.findChild<QPlainTextEdit *>(QStringLiteral("agentEgressPreviewCard"));
        const auto details =
            planCard.findChildren<QLabel *>(QStringLiteral("agentApprovalStepDetail"));
        const QString mark = QStringLiteral("执行时单独确认");
        QStringList texts;
        int marked = 0;
        for (QLabel *label : details) {
            texts << label->text();
            marked += label->text().contains(mark) ? 1 : 0;
        }
        check(preview != nullptr && preview->isHidden() && details.size() == 3 && marked == 1 &&
                  texts.value(1).contains(mark) &&
                  texts.value(0).contains(QStringLiteral("path: config/a.toml")) &&
                  texts.value(2).contains(QStringLiteral("enabled: false")) &&
                  !texts.join(QString()).contains(QLatin1Char('{')),
              "智能体 UI：计划卡按步骤画、只给 confirmEachTime 为真的步骤标注",
              texts.join(QStringLiteral("|")));
        auto *reason = planCard.findChild<QLabel *>(QStringLiteral("agentApprovalStepReason"));
        auto *target = planCard.findChild<QLabel *>(QStringLiteral("agentApprovalTarget"));
        auto *egress = planCard.findChild<QLabel *>(QStringLiteral("agentApprovalEgress"));
        check(reason != nullptr && reason->textFormat() == Qt::PlainText &&
                  reason->text() == QStringLiteral("<b>改</b>配置"),
              "智能体 UI：步骤理由按纯文本显示");
        check(target != nullptr &&
                  target->text() ==
                      AgentApprovalCard::tr("实例：%1").arg(QStringLiteral("机械动力")) &&
                  egress != nullptr && egress->isHidden(),
              "智能体 UI：计划卡写「实例：」；workflow-plan 不发出本机，外发行不显示",
              target != nullptr ? target->text() : QString());
        // 差异卡：「+ 」「- 」行分别着成功、危险色，正文行不动。
        planCard.setRequest(
            QJsonObject{{QStringLiteral("approvalId"), QStringLiteral("diff1")},
                        {QStringLiteral("target"), QStringLiteral("config/a.toml")},
                        {QStringLiteral("egress"),
                         QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                                     {QStringLiteral("reason"),
                                      QStringLiteral("需逐次确认；确认后仅发送脱敏片段。")}}},
                        {QStringLiteral("diff"),
                         QStringLiteral("--- 当前内容\n+++ 写入内容\n- a=1\n+ a=2\nb=3")}});
        const Theme::Tokens tk = Theme::tokens();
        const auto inkOf = [preview](int blockNumber) {
            if (preview == nullptr) return QColor();
            const QTextBlock block = preview->document()->findBlockByNumber(blockNumber);
            return block.begin().fragment().charFormat().foreground().color();
        };
        check(target != nullptr &&
                  target->text() ==
                      AgentApprovalCard::tr("目标：%1").arg(QStringLiteral("config/a.toml")) &&
                  egress != nullptr && egress->isHidden(),
              "智能体 UI：单步卡仍写「目标：」；fs.write（kind=local）不显示外发行",
              egress != nullptr ? egress->text() : QString());
        // 浅色主题给增删行垫整行淡底，深色主题不垫。
        const bool shaded =
            preview != nullptr &&
            preview->document()->findBlockByNumber(3).blockFormat().background().style() !=
                Qt::NoBrush;
        check(shaded == !Theme::isDark(), "智能体 UI：浅色主题差异行带淡底、深色不带");
        check(preview != nullptr && !preview->isHidden() &&
                  inkOf(2) == Theme::textTone(tk.dangerInk, tk.danger) &&
                  inkOf(3) == Theme::textTone(tk.okInk, tk.ok) && inkOf(4) != inkOf(3),
              "智能体 UI：差异行按增删着色", inkOf(2).name() + QLatin1Char('/') + inkOf(3).name());
        // 启动器写类卡（writeEgress，kind=local）不显示外发行；命令卡真把输出交给模型服务，照旧显示。
        planCard.setRequest(QJsonObject{
            {QStringLiteral("approvalId"), QStringLiteral("toggle1")},
            {QStringLiteral("displayName"), QStringLiteral("启停模组")},
            {QStringLiteral("egress"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                         {QStringLiteral("reason"), QStringLiteral("写操作审批，不发送文件内容。")}}}});
        check(egress != nullptr && egress->isHidden(),
              "智能体 UI：启动器写类卡（kind=local）不显示外发行",
              egress != nullptr ? egress->text() : QString());
        const QString commandReason =
            QCoreApplication::translate("AgentCommandTools", "命令输出会发送至当前模型服务。");
        planCard.setRequest(QJsonObject{
            {QStringLiteral("approvalId"), QStringLiteral("command1")},
            {QStringLiteral("displayName"), QStringLiteral("诊断命令")},
            {QStringLiteral("egress"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("command")},
                         {QStringLiteral("reason"), commandReason}}}});
        check(egress != nullptr && !egress->isHidden() &&
                  egress->text() == AgentApprovalCard::tr("外发：%1").arg(commandReason),
              "智能体 UI：命令卡显示「外发：命令输出会发送至当前模型服务。」",
              egress != nullptr ? egress->text() : QString());
    }

    // 安装资源卡（#283 D2-4b）：请求里的 rows 按序画成「标签 值」两列，值为空的行不出，
    // 预览框不再显示拼接文字；play 卡用同一套画法，行不变。
    {
        AgentApprovalCard card;
        const auto row = [](const char *key, const char *label, const QString &value) {
            return QJsonObject{{QStringLiteral("key"), QString::fromLatin1(key)},
                               {QStringLiteral("label"), QString::fromUtf8(label)},
                               {QStringLiteral("value"), value}};
        };
        // 表单里从上到下的值控件名（去掉前缀）。
        const auto shownKeys = [&card](const QString &prefix) {
            QStringList keys;
            auto *rows = card.findChild<QWidget *>(QStringLiteral("agentApprovalPlayRows"));
            auto *form = rows != nullptr ? qobject_cast<QFormLayout *>(rows->layout()) : nullptr;
            if (form == nullptr || rows->isHidden()) return keys;
            for (int i = 0; i < form->rowCount(); ++i) {
                QLayoutItem *item = form->itemAt(i, QFormLayout::FieldRole);
                if (item == nullptr || item->widget() == nullptr) continue;
                const QString name = item->widget()->objectName();
                if (name.startsWith(prefix)) keys << name.mid(prefix.size());
            }
            return keys;
        };
        const QString rowPrefix = QStringLiteral("agentApprovalRow_");
        card.setRequest(QJsonObject{
            {QStringLiteral("approvalId"), QStringLiteral("install1")},
            {QStringLiteral("displayName"), QStringLiteral("安装资源")},
            {QStringLiteral("summary"), QStringLiteral("将「Sodium」0.5.8 安装到「机械动力」。")},
            {QStringLiteral("egress"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                         {QStringLiteral("reason"), QStringLiteral("安装只写本机目录")}}},
            {QStringLiteral("preview"), QStringLiteral("类型｜模组\n版本｜0.5.8")},
            {QStringLiteral("rows"),
             QJsonArray{row("kind", "类型", QStringLiteral("模组")),
                        row("version", "版本", QStringLiteral("0.5.8")),
                        row("dependencies", "前置", QStringLiteral("Fabric API 0.92.2")),
                        row("size", "下载大小", QStringLiteral("1.2 MB")),
                        row("source", "来源", QStringLiteral("Modrinth")),
                        row("existing", "已存在", QStringLiteral("1 个同名文件，不重复下载"))}}});
        auto *installPreview =
            card.findChild<QPlainTextEdit *>(QStringLiteral("agentEgressPreviewCard"));
        auto *dependencies = card.findChild<QLabel *>(rowPrefix + QStringLiteral("dependencies"));
        auto *installEgress = card.findChild<QLabel *>(QStringLiteral("agentApprovalEgress"));
        check(installEgress != nullptr && installEgress->isHidden(),
              "智能体 UI：安装资源卡 kind=local 不发出本机，外发行不显示",
              installEgress != nullptr ? installEgress->text() : QString());
        check(shownKeys(rowPrefix) == QStringList{QStringLiteral("kind"), QStringLiteral("version"),
                                                  QStringLiteral("dependencies"),
                                                  QStringLiteral("size"), QStringLiteral("source"),
                                                  QStringLiteral("existing")} &&
                  dependencies != nullptr && dependencies->textFormat() == Qt::PlainText &&
                  dependencies->text() == QStringLiteral("Fabric API 0.92.2") &&
                  installPreview != nullptr && installPreview->isHidden(),
              "智能体 UI：安装资源卡按 rows 顺序画行、预览框不显示",
              shownKeys(rowPrefix).join(QLatin1Char(',')));
        card.setRequest(QJsonObject{
            {QStringLiteral("approvalId"), QStringLiteral("install2")},
            {QStringLiteral("displayName"), QStringLiteral("安装资源")},
            {QStringLiteral("rows"),
             QJsonArray{row("kind", "类型", QStringLiteral("光影")),
                        row("dependencies", "前置", QStringLiteral("  ")),
                        row("source", "来源", QStringLiteral("CurseForge"))}}});
        check(shownKeys(rowPrefix) ==
                      QStringList{QStringLiteral("kind"), QStringLiteral("source")} &&
                  card.findChild<QLabel *>(rowPrefix + QStringLiteral("dependencies")) == nullptr,
              "智能体 UI：安装资源卡值为空的行不出", shownKeys(rowPrefix).join(QLatin1Char(',')));
        card.setRequest(QJsonObject{
            {QStringLiteral("approvalId"), QStringLiteral("play1")},
            {QStringLiteral("play"),
             QJsonObject{{QStringLiteral("instanceName"), QStringLiteral("机械动力")},
                         {QStringLiteral("minecraftVersion"), QStringLiteral("1.20.1")},
                         {QStringLiteral("loader"),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("Forge")},
                                      {QStringLiteral("version"), QStringLiteral("47.3.0")}}},
                         {QStringLiteral("source"), QStringLiteral("Modrinth")},
                         {QStringLiteral("downloadSize"), 1048576}}}});
        const QString playPrefix = QStringLiteral("agentApprovalPlay_");
        auto *loader = card.findChild<QLabel *>(playPrefix + QStringLiteral("loader"));
        check(shownKeys(playPrefix) ==
                      QStringList{QStringLiteral("instanceName"), QStringLiteral("minecraftVersion"),
                                  QStringLiteral("loader"), QStringLiteral("source"),
                                  QStringLiteral("downloadSize")} &&
                  shownKeys(rowPrefix).isEmpty() && loader != nullptr &&
                  loader->text() == QStringLiteral("Forge 47.3.0"),
              "智能体 UI：play 卡的行不变", shownKeys(playPrefix).join(QLatin1Char(',')));
    }

    // #136：960×620 与 1280×800 两档窗口，多会话 + 长对话时竖滑条计数。
    {
        QList<AgentView::SessionMeta> manySessions;
        for (int i = 0; i < 18; ++i) {
            AgentView::SessionMeta m;
            m.id = QStringLiteral("cnt-%1").arg(i);
            m.title = QStringLiteral("排错会话 #%1：光影与模组分析").arg(i + 1);
            m.updatedAt = QDateTime::currentDateTimeUtc().addSecs(-i * 1800);
            manySessions.append(m);
        }
        QList<AgentView::Message> longChat;
        for (int i = 0; i < 20; ++i) {
            longChat.append(messageFor(i % 2 == 0,
                                       QStringLiteral("第 %1 条长对话消息，用于确保对话流超过视口高度并显示竖向滚动条。").arg(i + 1),
                                       AgentView::MessageStatus::Complete));
        }
        page->setSessions(manySessions);
        page->setCurrentSession(QStringLiteral("cnt-0"));
        page->setMessages(longChat);
        const auto countPageBars = [page] {
            int count = 0;
            for (QScrollBar *bar : page->findChildren<QScrollBar *>()) {
                if (bar->orientation() == Qt::Vertical && bar->isVisible()) ++count;
            }
            return count;
        };
        // 本模块没挂 Theme::apply()，滑条按 Fusion 出厂宽 14 画；产品里应用样式表把它钉在
        // scrollBarThickness()，页眉 / 输入岛让出的 scrollBarGutterInset() 也按这个宽算。照产品那条规则挂上再量。
        if (auto *messageScroll = page->findChild<QScrollArea *>(QStringLiteral("agentMessageScroll")))
            messageScroll->verticalScrollBar()->setStyleSheet(
                QStringLiteral("QScrollBar:vertical { width: %1px; margin: 0px; }").arg(Theme::scrollBarThickness()));
        for (const QSize size : {QSize(960, 620), QSize(1280, 800)}) {
            window.resize(size);
            for (int i = 0; i < 4; ++i) QApplication::processEvents();
            page->closeSessionDrawer();
            QApplication::processEvents();
            const int closedBars = countPageBars();
            check(closedBars == 1,
                  "智能体 UI（#136）：抽屉关闭时整页竖滑条为 1 条",
                  QStringLiteral("%1x%2 closedBars=%3").arg(size.width()).arg(size.height()).arg(closedBars));
            const auto rightOf = [page](const char *name) {
                const auto *widget = page->findChild<QWidget *>(QString::fromLatin1(name));
                return widget != nullptr ? widget->mapTo(page, QPoint(widget->width(), 0)).x() : -1;
            };
            const int headerRight = rightOf("agentChatHeader");
            check(headerRight > 0 && headerRight == rightOf("agentMessageHost") && headerRight == rightOf("agentComposerRow"),
                  "智能体 UI（#136）：页眉、对话列、输入岛右缘对齐",
                  QStringLiteral("%1x%2 header=%3 column=%4 composer=%5")
                      .arg(size.width()).arg(size.height()).arg(headerRight)
                      .arg(rightOf("agentMessageHost")).arg(rightOf("agentComposerRow")));
            page->openSessionDrawer();
            for (int i = 0; i < 4; ++i) QApplication::processEvents();
            const int openBars = countPageBars();
            check(openBars == 2,
                  "智能体 UI（#136）：抽屉打开时只多抽屉列表那 1 条竖滑条",
                  QStringLiteral("%1x%2 openBars=%3").arg(size.width()).arg(size.height()).arg(openBars));
            page->closeSessionDrawer();
            QApplication::processEvents();
        }
        page->clearMessages();
        page->setSessions(sessions);
        page->setCurrentSession(QStringLiteral("s0"));
        QApplication::processEvents();
    }

    // 加密存储收进 ⋯ 菜单：开关 + 一句「标题和时间仍为明文。」，右上角不再挂状态字。
    QWidget *more = page->moreMenu();
    page->setEncryptionChecked(true);
    auto *encrypt = more != nullptr ? more->findChild<QCheckBox *>(QStringLiteral("agentEncryptSessionCheck")) : nullptr;
    auto *encryptNote = more != nullptr ? more->findChild<QLabel *>(QStringLiteral("agentEncryptNote")) : nullptr;
    check(encrypt != nullptr && encrypt->isChecked(), "智能体 UI：⋯ 菜单里的加密开关显示当前状态");
    check(encryptNote != nullptr && encryptNote->text().contains(QStringLiteral("明文")),
          "智能体 UI：加密开关下注明标题和时间仍为明文");
    check(page->findChild<QWidget *>(QStringLiteral("agentEncryptionStatus")) == nullptr &&
              page->findChild<QWidget *>(QStringLiteral("agentModeChip")) == nullptr &&
              page->findChild<QWidget *>(QStringLiteral("agentModelCombo")) == nullptr,
          "智能体 UI：不再有加密状态字、「自由对话」假胶囊和单选项模型下拉");
    page->openMoreMenu();
    check(more != nullptr && more->isVisible() && more->findChild<QWidget *>(QStringLiteral("agentExportAction")) != nullptr &&
              more->findChild<QWidget *>(QStringLiteral("agentDeleteAction")) != nullptr,
          "智能体 UI：⋯ 菜单可弹出，含导出与删除会话");
    if (more != nullptr) more->hide();

    AgentSettingsPage settings;
    auto *keyEdit = settings.findChild<QLineEdit *>(QStringLiteral("agentApiKeyEdit"));
    auto *reveal = settings.findChild<QToolButton *>(QStringLiteral("agentApiKeyRevealButton"));
    check(keyEdit != nullptr && keyEdit->echoMode() == QLineEdit::Password,
          "设置页：API Key 默认遮挡");
    check(reveal != nullptr, "设置页：眼睛按钮存在");
    if (reveal != nullptr) {
        reveal->setChecked(true);
        check(keyEdit->echoMode() == QLineEdit::Normal, "设置页：眼睛点开显示明文");
        reveal->setChecked(false);
        check(keyEdit->echoMode() == QLineEdit::Password, "设置页：再点一下恢复遮挡");
    }
    AgentView::ProviderDraft profile;
    profile.id = QStringLiteral("default");
    profile.name = QStringLiteral("测试服务");
    profile.baseUrl = QStringLiteral("https://api.example.com/v1");
    profile.model = QStringLiteral("test-model");
    settings.setProfile(profile, true, QStringLiteral("credential-manager"));
    check(keyEdit->text().isEmpty() && keyEdit->placeholderText().contains(QStringLiteral("留空不修改")),
          "设置页：已保存 key 时不回显，占位文字说明留空不修改");
    auto *baseUrl = settings.findChild<QLineEdit *>(QStringLiteral("agentBaseUrlEdit"));
    auto *preview = settings.findChild<QLabel *>(QStringLiteral("agentFinalUrlPreview"));
    check(baseUrl != nullptr && preview != nullptr &&
              preview->text().contains(QStringLiteral("https://api.example.com/v1/chat/completions")),
          "设置页：显示最终请求 URL 预览", preview != nullptr ? preview->text() : QString());
    // 101：和设置页同一套部件 —— 高级收在 ExpandSection 里（默认收起），开关是 ToggleSwitch，整页没有原生勾选框和带框分组。
    auto *advanced = settings.findChild<SettingsParts::ExpandSection *>(QStringLiteral("agentAdvancedGroup"));
    auto *authMode = settings.findChild<QComboBox *>(QStringLiteral("agentAuthModeCombo"));
    check(advanced != nullptr && !advanced->expanded() && authMode != nullptr &&
              advanced->isAncestorOf(authMode),
          "设置页：协议适配收在默认收起的「高级」里");
    check(settings.findChildren<QCheckBox *>().isEmpty() && settings.findChildren<QGroupBox *>().isEmpty(),
          "设置页：没有原生勾选框和带框分组");
    bool allSwitches = true;
    for (const char *name : {"agentEgressStrictCheck", "agentDiagnoseCommandsToggle",
                             "agentRepairCasesToggle", "agentStreamCheck",
                             "agentSendTemperatureCheck", "agentSendToolChoiceCheck"})
        allSwitches = allSwitches && settings.findChild<ToggleSwitch *>(QString::fromLatin1(name)) != nullptr;
    check(allSwitches, "设置页：六个开关都是 ToggleSwitch");
    // 展开「高级」并在宽窗口下排版，断言整页每个 ToggleSwitch 宽度等于自身 sizeHint（不拉成长条）。
    if (advanced != nullptr) advanced->setExpanded(true, false);
    settings.resize(760, 720);
    settings.show();
    for (int i = 0; i < 4; ++i) QApplication::processEvents();
    const QList<ToggleSwitch *> switches = settings.findChildren<ToggleSwitch *>();
    QString badSwitchWidth;
    for (ToggleSwitch *sw : switches) {
        if (sw->width() != sw->sizeHint().width()) {
            badSwitchWidth += QStringLiteral("%1(%2!=%3) ")
                                  .arg(sw->objectName())
                                  .arg(sw->width())
                                  .arg(sw->sizeHint().width());
        }
    }
    check(switches.size() >= 6 && badSwitchWidth.isEmpty(),
          "设置页：所有开关宽度等于自身 sizeHint（不被 Column 拉成长条）", badSwitchWidth);
    settings.hide();
    // 公共防护：SettingsGroup::addRow 即使误传 Placement::Column，ToggleSwitch 也强制按 Natural 摆。
    {
        QWidget guardHost;
        guardHost.resize(720, 200);
        auto *layout = new QVBoxLayout(&guardHost);
        auto *group = new SettingsParts::SettingsGroup(QStringLiteral("防护测试"), &guardHost);
        auto *sw = new ToggleSwitch(group);
        sw->setObjectName(QStringLiteral("guardToggleSwitch"));
        group->addRow(SettingsParts::RowSpec{QStringLiteral("开关"), QString(), QString(),
                                             SettingsParts::Placement::Column, QString()},
                      sw);
        layout->addWidget(group);
        guardHost.show();
        for (int i = 0; i < 4; ++i) QApplication::processEvents();
        check(sw->width() == sw->sizeHint().width(),
              "SettingsGroup::addRow 防护：误传 Column 时 ToggleSwitch 仍按自身 sizeHint 摆",
              QStringLiteral("width=%1 hint=%2").arg(sw->width()).arg(sw->sizeHint().width()));
        guardHost.hide();
    }
    // 深色主题下 QToolButton（思考过程 / 工具卡详情）悬停与展开均不出现原生白块，文字可见。
    {
        const Theme::Spec previousSpec = Theme::current();
        Theme::setSpec(Theme::presetSpec(QStringLiteral("dark")));
        Theme::apply(*qApp);

        QWidget darkHost;
        darkHost.setAutoFillBackground(true);
        darkHost.resize(640, 480);
        auto *box = new QVBoxLayout(&darkHost);
        AgentView::Message msg;
        msg.id = QStringLiteral("dark-m1");
        msg.reasoning = QStringLiteral("核对模组版本与加载器。");
        msg.content = QStringLiteral("准备安装。");
        auto *msgView = new AgentMessageView(msg, &darkHost);
        AgentView::ToolCard card;
        card.id = QStringLiteral("dark-t1");
        card.title = QStringLiteral("查看整合包版本");
        card.summary = QStringLiteral("CurseForge · 49 个版本");
        card.detail = QStringLiteral("All the Mods 10 - 8.6 · 2026-11-14 · 196.3 MB\n共 49 个版本");
        card.rawDetail = QStringLiteral("{\n  \"fileSize\": 205884168,\n  \"version\": \"8.6\",\n  \"url\": \"https://example.com/very/long/path/without/spaces/all-the-mods-10-8.6.0-neoforge-1.21.1.zip\"\n}");
        card.status = AgentView::ToolCardStatus::Done;
        auto *toolView = new AgentToolCard(card, &darkHost);
        box->addWidget(msgView);
        box->addWidget(toolView);
        darkHost.show();
        for (int i = 0; i < 4; ++i) QApplication::processEvents();

        // 截整个深色宿主窗口并按按钮在宿主里的坐标取样，才能量到半透明底色叠在深色页底后的真实像素。
        auto sampleCornerLuma = [&darkHost](QToolButton *btn) -> int {
            const QImage img = darkHost.grab().toImage().convertToFormat(QImage::Format_ARGB32);
            const QPoint pt = btn->mapTo(&darkHost, QPoint(3, 3));
            if (!img.rect().contains(pt)) return 255;
            const QRgb px = img.pixel(pt);
            return (qRed(px) * 299 + qGreen(px) * 587 + qBlue(px) * 114) / 1000;
        };
        auto checkToolButton = [&](QToolButton *btn, const char *label) {
            if (btn == nullptr) {
                check(false, label, QStringLiteral("button missing"));
                return;
            }
            // 悬停态：底色保持深色淡底，不画白块（明度 < 110）。
            btn->setChecked(false);
            btn->setAttribute(Qt::WA_UnderMouse, true);
            const QPointF c(btn->rect().center());
            const QPointF g(btn->mapToGlobal(btn->rect().center()));
            QEnterEvent enter(c, c, g);
            QApplication::sendEvent(btn, &enter);
            QHoverEvent hover(QEvent::HoverEnter, c, g, QPointF(-1, -1));
            QApplication::sendEvent(btn, &hover);
            QApplication::processEvents();
            const int hoverLuma = sampleCornerLuma(btn);
            btn->setAttribute(Qt::WA_UnderMouse, false);
            QHoverEvent leave(QEvent::HoverLeave, QPointF(-1, -1), QPointF(-1, -1), c);
            QApplication::sendEvent(btn, &leave);
            // 勾选展开态：底色保持深色强调淡底，不画亮白框（明度 < 120）。
            btn->setChecked(true);
            QApplication::processEvents();
            const int checkedLuma = sampleCornerLuma(btn);
            check(hoverLuma < 110 && checkedLuma < 120, label,
                  QStringLiteral("hoverLuma=%1 checkedLuma=%2").arg(hoverLuma).arg(checkedLuma));
        };
        checkToolButton(msgView->findChild<QToolButton *>(QStringLiteral("agentReasoningToggle")),
                        "深色主题：思考过程 QToolButton 悬停与展开均不出现白块");
        checkToolButton(toolView->findChild<QToolButton *>(QStringLiteral("agentToolToggle")),
                        "深色主题：工具卡「详情」QToolButton 悬停与展开均不出现白块");
        // #535 单 I：工具卡「原始数据」折叠层行为、等宽字体、不撑破宽度、rawDetail 为空隐藏按钮。
        {
            auto *detailToggle = toolView->findChild<QToolButton *>(QStringLiteral("agentToolToggle"));
            auto *detailLabel = toolView->findChild<QLabel *>(QStringLiteral("agentToolDetail"));
            auto *rawToggle = toolView->findChild<QToolButton *>(QStringLiteral("agentToolRawToggle"));
            auto *rawEdit = toolView->findChild<QPlainTextEdit *>(QStringLiteral("agentToolRawDetail"));
            // 此时「详情」已在上面的检查中处于展开状态，应先显示人类可读摘要、「原始数据」按钮可见且原始区收起。
            check(detailLabel != nullptr && detailLabel->isVisible() &&
                      !detailLabel->text().trimmed().startsWith(QLatin1Char('{')) && rawToggle != nullptr &&
                      rawToggle->isVisible() && rawToggle->autoRaise() && rawToggle->styleSheet().isEmpty() &&
                      rawEdit != nullptr && !rawEdit->isVisible(),
                  "工具卡：展开「详情」后先显示非 JSON 摘要，并显示收起态「原始数据」扁平钮",
                  QStringLiteral("detail=%1 rawBtn=%2 rawBox=%3")
                      .arg(detailLabel != nullptr ? detailLabel->text().left(24) : QStringLiteral("<null>"))
                      .arg(rawToggle != nullptr && rawToggle->isVisible())
                      .arg(rawEdit != nullptr && rawEdit->isVisible()));
            checkToolButton(rawToggle, "深色主题：工具卡「原始数据」QToolButton 悬停与展开均不出现白块");
            const bool rawShown = rawEdit != nullptr && rawEdit->isVisible();
            const QString rawText = rawEdit != nullptr ? rawEdit->toPlainText() : QString();
            const bool mono = rawEdit != nullptr && rawEdit->font().fixedPitch() &&
                              rawEdit->font().family() ==
                                  QFontDatabase::systemFont(QFontDatabase::FixedFont).family();
            const bool readOnly = rawEdit != nullptr && rawEdit->isReadOnly();
            const bool fitsWidth = toolView->width() <= darkHost.width();
            check(rawShown && readOnly && mono && rawText.trimmed().startsWith(QLatin1Char('{')) &&
                      rawText.contains(QStringLiteral("\"fileSize\"")) && fitsWidth,
                  "工具卡：点击「原始数据」后展开等宽只读 JSON 且不撑破卡片宽度",
                  QStringLiteral("shown=%1 ro=%2 mono=%3 width=%4/%5 head=%6")
                      .arg(rawShown)
                      .arg(readOnly)
                      .arg(mono)
                      .arg(toolView->width())
                      .arg(darkHost.width())
                      .arg(rawText.left(24)));
            // 收起「详情」时，「原始数据」按钮与 JSON 区域一并收起。
            if (detailToggle != nullptr) detailToggle->setChecked(false);
            QApplication::processEvents();
            check(rawToggle != nullptr && !rawToggle->isVisible() && rawEdit != nullptr && !rawEdit->isVisible(),
                  "工具卡：收起「详情」后「原始数据」按钮与内容一并隐藏");
            // rawDetail 为空时，「原始数据」按钮不可见。
            AgentView::ToolCard noRaw = card;
            noRaw.rawDetail.clear();
            toolView->setCard(noRaw);
            if (detailToggle != nullptr) detailToggle->setChecked(true);
            QApplication::processEvents();
            check(detailLabel != nullptr && detailLabel->isVisible() && rawToggle != nullptr &&
                      !rawToggle->isVisible() && rawEdit != nullptr && !rawEdit->isVisible(),
                  "工具卡：rawDetail 为空时不显示「原始数据」按钮");
        }
        darkHost.hide();

        // 设置页三行提示：出错是危险色、测通是成功色、平常是次级墨色；一开始就露着，换主题后各自跟着变。
        {
            AgentSettingsPage inkPage;
            inkPage.show();
            const auto theme = [](const char *id) {
                Theme::setSpec(Theme::presetSpec(QString::fromLatin1(id)));
                Theme::apply(*qApp);
                QApplication::processEvents();
            };
            const auto ink = [&inkPage](const char *name, const QColor &want, const QString &what) {
                QApplication::processEvents();
                auto *label = inkPage.findChild<QLabel *>(QString::fromLatin1(name));
                const QColor got = inkOf(label);
                check(label->isVisible() && sameColor(got, want), QStringLiteral("提示字色：") + what,
                      rgbText(got) + QStringLiteral(" 应为 ") + rgbText(want));
            };
            const char *notes[] = {"agentSettingsStatus", "agentModelListNote", "agentTestResultLabel"};
            const QString text = QStringLiteral("尚未填写搜索服务密钥。");
            for (const auto &[from, to] : {std::pair{"dark", "emerald"}, std::pair{"emerald", "dark"}}) {
                const QString tag = QStringLiteral("（%1）").arg(QLatin1String(from));
                theme(from);
                inkPage.setStatus(text);
                inkPage.setModelsNote(text);
                ink(notes[0], Theme::tokens().secondary, QStringLiteral("状态平常是次级墨色") + tag);
                ink(notes[1], Theme::tokens().secondary, QStringLiteral("模型列表平常是次级墨色") + tag);
                inkPage.setStatus(text, true);
                inkPage.setModelsNote(text, true);
                inkPage.setTestResult(text, false);
                for (const char *name : notes)
                    ink(name, Theme::dangerColor(qApp->palette()), QLatin1String(name) + QStringLiteral(" 出错是危险色") + tag);
                theme(to);
                for (const char *name : notes)
                    ink(name, Theme::dangerColor(qApp->palette()),
                        QLatin1String(name) + QStringLiteral(" 换主题后仍是危险色") + tag);
                inkPage.setTestResult(text, true);
                ink(notes[2], Theme::okColor(qApp->palette()), QStringLiteral("测通是成功色") + tag);
                inkPage.setStatus(text);
                inkPage.setModelsNote(text);
                ink(notes[0], Theme::tokens().secondary, QStringLiteral("状态恢复成次级墨色") + tag);
                ink(notes[1], Theme::tokens().secondary, QStringLiteral("模型列表恢复成次级墨色") + tag);
                theme(from);
                ink(notes[0], Theme::tokens().secondary, QStringLiteral("恢复后再换主题，仍是次级墨色") + tag);
                ink(notes[2], Theme::okColor(qApp->palette()), QStringLiteral("成功色换主题后仍对") + tag);
            }
        }

        Theme::setSpec(previousSpec);
        Theme::apply(*qApp);
    }
    check(reveal != nullptr && reveal->text().isEmpty() && !reveal->icon().isNull(),
          "设置页：眼睛按钮是画出来的图标，不靠可能缺字形的 emoji");
    auto *privacy = settings.findChild<QLabel *>(QStringLiteral("agentPrivacyText"));
    const QString standardText = privacy != nullptr ? privacy->text() : QString();
    settings.setStrictEgress(true);
    check(settings.strictEgress(), "设置页：严格模式可切换");
    check(privacy != nullptr && privacy->wordWrap() && standardText.contains(QStringLiteral("崩溃报告")) &&
              privacy->text() != standardText && privacy->text().contains(QStringLiteral("逐次确认")) &&
              privacy->text().contains(QStringLiteral("永远不会发送")),
          "设置页：隐私说明换行显示，随严格模式切换写明会发出去什么", privacy != nullptr ? privacy->text() : QString());
    bool noCodename = true;
    for (QLabel *label : settings.findChildren<QLabel *>())
        noCodename = noCodename && !label->text().contains(QStringLiteral("Stage"));
    check(noCodename, "设置页：界面上不出现 Stage 1A 之类的内部代号");
    auto *save = settings.findChild<QPushButton *>(QStringLiteral("agentSaveButton"));
    auto *removeProfile = settings.findChild<QPushButton *>(QStringLiteral("agentDeleteProfileButton"));
    check(save != nullptr && removeProfile != nullptr && save->parentWidget() != removeProfile->parentWidget() &&
              !removeProfile->isAncestorOf(save),
          "设置页：「删除此配置」不和「保存」挤在同一行");
    check(settings.findChild<QWidget *>(QStringLiteral("agentMcpList")) == nullptr,
          "设置页：Stage 1A 不显示 MCP 一栏");
    return 0;
}

#include "UiAgentCheck.moc"
