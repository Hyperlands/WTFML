// 账号页两处问题的离屏样张（开发用，不进 ctest、不进启动器）：
//   ① 删除所选账号后列表里的强调底色（issue #326）：第一 / 中间 / 最后一个账号各删一次，
//      先选中再点「删除所选」、模拟 MainWindow 那一发重建（删当前账号 = 没有当前账号），
//      并把鼠标停在被删那一行原来的位置上，拍删除前 / 后各一张列表。
//   ③ 「登录缺失」提示（issue #325）：旧版只有「确定」，新版多一颗「去登录」。
//   ② 皮肤模型下拉框（issue #327）：收起 / 悬停 / 展开三态，连同弹层一起拼进窗口截图。
// 用法：QT_QPA_PLATFORM=offscreen ui_check_account_fix_shots <输出目录> [前缀，默认 after]
#include "Support.hpp"

#include "AccountSkinDialog.hpp"
#include "InlineMessage.hpp"
#include "MainWindowUI.hpp"
#include "OverlayHost.hpp"
#include "Theme.hpp"

#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFontDatabase>
#include <QHoverEvent>
#include <QListWidget>
#include <QMainWindow>
#include <QPainter>
#include <QPushButton>
#include <QSettings>
#include <QTimer>
#include <QTemporaryDir>

namespace {

using Row = AccountSkinDialog::AccountRow;

QList<Row> makeRows(int currentIndex) {
    const QStringList names{QStringLiteral("Steve"), QStringLiteral("Alex"), QStringLiteral("Notch"),
                            QStringLiteral("Herobrine")};
    QList<Row> rows;
    for (int i = 0; i < names.size(); ++i) {
        Row row;
        row.uuid = QStringLiteral("uuid-%1").arg(i);
        row.name = names.at(i);
        row.offline = true;
        row.current = i == currentIndex;
        rows.append(row);
    }
    return rows;
}

}  // namespace

int UiAccountFixShots(QApplication &app) {
    Anim::setEnabled(false);
    QTemporaryDir settingsDir(QDir::current().filePath(QStringLiteral(".af-shots-XXXXXX")));
    if (!settingsDir.isValid()) return 2;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir.path());
    app.setOrganizationName(QStringLiteral("WTFMLAccountFixShots"));
    app.setApplicationName(QStringLiteral("AccountFixShots"));
    app.setStyle(Theme::createStyle());
    const QString fontPath = QDir(qEnvironmentVariable("WINDIR")).filePath(QStringLiteral("Fonts/msyh.ttc"));
    const int fontId = QFile::exists(fontPath) ? QFontDatabase::addApplicationFont(fontPath) : -1;
    const QStringList families = QFontDatabase::applicationFontFamilies(fontId);
    app.setFont(QFont(families.isEmpty() ? QStringLiteral("Microsoft YaHei UI") : families.first(), 9));

    const QString out = app.arguments().size() > 1
                            ? app.arguments().at(1)
                            : QDir::current().filePath(QStringLiteral("build/account-fix-shots"));
    const QString prefix = app.arguments().size() > 2 ? app.arguments().at(2) : QStringLiteral("after");
    QDir().mkpath(out);
    const auto settle = [&app] {
        for (int i = 0; i < 12; ++i) app.processEvents();
    };
    int saved = 0;

    for (const QString &preset : {QStringLiteral("dark"), QStringLiteral("emerald")}) {
        Theme::setSpec(Theme::presetSpec(preset));
        Theme::apply(app);
        const QString tone = preset == QStringLiteral("dark") ? QStringLiteral("dark") : QStringLiteral("light");

        QMainWindow window;
        MainWindowUI ui(&window);
        window.resize(780, 700);  // 离屏屏幕只有 800 宽，窗口再宽弹层会被挤回左边
        window.show();
        auto *dialog = new AccountSkinDialog(&window);
        QList<Row> rows;
        dialog->setOfflineSkinState(true, false);
        // 和 MainWindow::onAccountRemoveRequested 一样：删掉当前账号 = 没有当前账号，再整表重建。
        QObject::connect(dialog, &AccountSkinDialog::removeRequested, dialog, [&](const QString &uuid) {
            for (int i = 0; i < rows.size(); ++i) {
                if (rows.at(i).uuid == uuid) {
                    rows.removeAt(i);
                    break;
                }
            }
            dialog->setAccounts(rows);
        });
        ui.overlay()->showPage(dialog, AccountSkinDialog::windowTitle());
        auto *list = dialog->findChild<QListWidget *>(AccountSkinDialog::accountListName());
        settle();

        // ---- #326 ----
        struct Case {
            const char *name;
            int current;   // 当前账号是第几个
            int selected;  // 删除前选中并删掉的是第几个
        };
        const Case cases[] = {{"first-current", 0, 0},    {"middle-current", 1, 1}, {"last-current", 3, 3},
                              {"middle-other", 0, 1},     {"last-other", 0, 3}};
        for (const Case &c : cases) {
            rows = makeRows(c.current);
            dialog->setAccounts(rows);
            settle();
            list->setCurrentRow(c.selected);
            settle();
            const QRect crop = QRect(list->mapTo(&window, QPoint(-6, -6)), list->size() + QSize(12, 12));
            const QImage before = window.grab().toImage().copy(crop);
            // 鼠标停在选中行的「删除所选」上：点完删除，指针还在原地。
            const QRect rowRect = list->visualItemRect(list->item(c.selected));
            const QPointF at = rowRect.center();
            QApplication::sendEvent(list->viewport(), new QHoverEvent(QEvent::HoverEnter, at, list->viewport()->mapToGlobal(at), QPointF(-1, -1)));
            if (auto *button = dialog->findChild<QPushButton *>(AccountSkinDialog::removeButtonName())) button->click();
            QApplication::sendEvent(list->viewport(), new QHoverEvent(QEvent::HoverMove, at, list->viewport()->mapToGlobal(at), at));
            settle();
            const QImage after = window.grab().toImage().copy(crop);
            QImage pair(before.width() * 2 + 10, before.height(), QImage::Format_RGB32);
            pair.fill(Qt::black);
            QPainter p(&pair);
            p.drawImage(0, 0, before);
            p.drawImage(before.width() + 10, 0, after);
            p.end();
            const QString file = QDir(out).filePath(QStringLiteral("%1-326-%2-%3.png").arg(prefix, QString::fromLatin1(c.name), tone));
            if (pair.save(file)) ++saved;
            std::printf("%s: after delete current row=%d selected=%s count=%d\n", qPrintable(QFileInfo(file).fileName()),
                        list->currentRow(), qPrintable(dialog->selectedUuid()), list->count());
        }

        // ---- #327 ----
        auto *combo = dialog->findChild<QComboBox *>(AccountSkinDialog::variantComboName());
        if (combo != nullptr) {
            rows = makeRows(0);
            dialog->setAccounts(rows);
            settle();
            const QRect cr(combo->mapTo(&window, QPoint(-14, -34)), QSize(combo->width() + 28, 200));
            QVector<QImage> states;
            states << window.grab().toImage().copy(cr);
            combo->setAttribute(Qt::WA_UnderMouse, true);
            combo->update();
            settle();
            states << window.grab().toImage().copy(cr);
            combo->showPopup();
            settle();
            QImage open = window.grab().toImage();
            if (QWidget *popup = combo->view()->window(); popup != nullptr && popup->isVisible()) {
                const QImage popImg = popup->grab().toImage();
                QPainter p(&open);
                p.drawImage(window.mapFromGlobal(popup->mapToGlobal(QPoint())), popImg);
            }
            states << open.copy(cr);
            combo->hidePopup();
            combo->setAttribute(Qt::WA_UnderMouse, false);
            settle();
            // 对照：同一页里放一只没做任何处理的下拉框，同样展开拍一张（公共画法的样子）。
            auto *ref = new QComboBox(dialog);
            ref->addItems({QStringLiteral("经典（Steve）"), QStringLiteral("纤细（Alex）")});
            ref->setFixedWidth(combo->width());
            ref->move(combo->mapTo(dialog, QPoint(0, 0)) + QPoint(0, 260));
            ref->show();
            ref->setAttribute(Qt::WA_UnderMouse, true);  // 展开时鼠标仍停在框上
            settle();
            ref->showPopup();
            settle();
            const QRect rr(ref->mapTo(&window, QPoint(-14, -34)), QSize(ref->width() + 28, 200));
            QImage refOpen = window.grab().toImage();
            if (QWidget *popup = ref->view()->window(); popup != nullptr && popup->isVisible()) {
                QPainter rp(&refOpen);
                rp.drawImage(window.mapFromGlobal(popup->mapToGlobal(QPoint())), popup->grab().toImage());
            }
            states << refOpen.copy(rr);
            ref->hidePopup();
            delete ref;
            settle();
            QImage strip(cr.width() * states.size() + 10 * (states.size() - 1), cr.height(), QImage::Format_RGB32);
            strip.fill(Qt::black);
            QPainter p(&strip);
            for (int i = 0; i < states.size(); ++i) p.drawImage(i * (cr.width() + 10), 0, states.at(i));
            p.end();
            const QString file = QDir(out).filePath(QStringLiteral("%1-327-combo-%2.png").arg(prefix, tone));
            if (strip.save(file)) ++saved;
        }
        ui.overlay()->closeOverlay();
        settle();

        // ---- #325 ----
        const QString title = QStringLiteral("登录缺失");
        const QString text = QStringLiteral("请先登录微软账号，或在「管理账号与皮肤」中添加离线账号。");
        for (const bool withButton : {false, true}) {
            QImage shot;
            QTimer::singleShot(150, &window, [&] {
                settle();
                shot = window.grab().toImage();
                if (auto *box = window.findChild<InlineMessageBox *>()) box->reject();
            });
            if (withButton) {
                InlineMessage::ask(ui.overlay(), MessageKind::Warning, title, text,
                                   {QStringLiteral("确定"), QStringLiteral("去登录")}, 1);
            } else {
                InlineMessage::warning(ui.overlay(), title, text);
            }
            const QString file = QDir(out).filePath(QStringLiteral("%1-325-login-missing-%2-%3.png")
                                                        .arg(prefix, withButton ? QStringLiteral("new") : QStringLiteral("old"), tone));
            if (shot.save(file)) ++saved;
        }
        window.hide();
    }
    std::printf("account-fix shots: %d saved to %s\n", saved, qPrintable(out));
    std::fflush(stdout);
    return saved > 0 ? 0 : 1;
}
