#pragma once
// 接线检查：界面发了信号却没人接。智能体与联机两份真主窗口测试共用。
#include <QMetaMethod>
#include <QObject>
#include <QStringList>

// isSignalConnected 是 protected：经派生类的 using 取成员指针，不碰 Qt 私有头。
struct SignalPeek : QObject {
    using QObject::isSignalConnected;
};

// obj 本类（不含基类）声明的信号里，没有任何接收方的那些。
inline QStringList unconnectedSignals(const QObject *obj) {
    QStringList out;
    const QMetaObject *mo = obj->metaObject();
    bool (QObject::*connected)(const QMetaMethod &) const = &SignalPeek::isSignalConnected;
    for (int i = mo->methodOffset(); i < mo->methodCount(); ++i) {
        const QMetaMethod m = mo->method(i);
        if (m.methodType() != QMetaMethod::Signal || (m.attributes() & QMetaMethod::Cloned)) continue;
        if (!(obj->*connected)(m))
            out << QString::fromLatin1(mo->className()) + QStringLiteral("::") +
                       QString::fromLatin1(m.methodSignature());
    }
    return out;
}

// root 本身，加上它名下类名以 Agent 或 Hud 开头的子对象（我们自己的控件），逐个查。
inline QStringList unconnectedSignalsUnder(const QObject *root) {
    QStringList out = unconnectedSignals(root);
    for (const QObject *child : root->findChildren<QObject *>()) {
        const QString cls = QString::fromLatin1(child->metaObject()->className());
        if (cls.startsWith(QStringLiteral("Agent")) || cls.startsWith(QStringLiteral("Hud")))
            out << unconnectedSignals(child);
    }
    out.removeDuplicates();
    return out;
}
