/**
 * @file PreeditPlaceholderFilter.hpp
 * @brief 多行输入框组字时让开占位提示（#314）。
 *
 * `QPlainTextEdit` / `QTextEdit` 只看文档是否为空来画占位提示，输入法的组字串不在文档里，
 * 所以空输入框里打 `bang wo` 时灰色提示会和组字串叠在一起。`QLineEdit` 自己认组字串，不受影响。
 *
 * 挂在 `QApplication` 上的一个事件过滤器，全仓每个多行输入框（含以后新建的）都不用逐个处理：
 * - 组字串非空、文档为空时，把占位文字存进动态属性并清空；
 * - 组字结束（提交或清空组字串）时，若此刻占位文字仍是空的就还原。
 *
 * 组字期间有人重设了占位文字（切换语言）：下一条输入法事件把新文字换进动态属性，结束时还原的是新文字。
 * 限制：组字期间有代码特意把占位文字设为空，组字结束时会被还原成组字前的文字。
 */
#pragma once

#include <QApplication>
#include <QEvent>
#include <QInputMethodEvent>
#include <QObject>
#include <QPlainTextEdit>
#include <QTextEdit>

class PreeditPlaceholderFilter : public QObject {
public:
    /// 往 @p app 上挂一次；重复调用不会挂第二个。
    static void install(QApplication &app) {
        const QString name = QStringLiteral("wtfmlPreeditPlaceholderFilter");
        if (app.findChild<QObject *>(name, Qt::FindDirectChildrenOnly) != nullptr) {
            return;
        }
        auto *filter = new PreeditPlaceholderFilter(&app);
        filter->setObjectName(name);
        app.installEventFilter(filter);
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (event->type() != QEvent::InputMethod) {
            return false;
        }
        const bool composing = !static_cast<QInputMethodEvent *>(event)->preeditString().isEmpty();
        if (auto *plain = qobject_cast<QPlainTextEdit *>(watched)) {
            update(plain, plain->document()->isEmpty(), composing);
        } else if (auto *rich = qobject_cast<QTextEdit *>(watched)) {
            update(rich, rich->document()->isEmpty(), composing);
        }
        return false;
    }

private:
    explicit PreeditPlaceholderFilter(QObject *parent) : QObject(parent) {}

    template <class Edit>
    static void update(Edit *edit, bool documentEmpty, bool composing) {
        constexpr const char *kSaved = "wtfmlPreeditPlaceholder";
        if (composing) {
            if (documentEmpty && !edit->placeholderText().isEmpty()) {
                edit->setProperty(kSaved, edit->placeholderText());
                edit->setPlaceholderText(QString());
            }
        } else if (const QVariant saved = edit->property(kSaved); saved.isValid()) {
            if (edit->placeholderText().isEmpty()) {
                edit->setPlaceholderText(saved.toString());
            }
            edit->setProperty(kSaved, QVariant());
        }
    }
};
