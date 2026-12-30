#include "ShellOpenWith.hpp"

#include <QDesktopServices>
#include <QFileInfo>
#include <QUrl>
#include <QWidget>

#ifdef Q_OS_WIN
#include <QDir>
#include <QProcess>
#include <windows.h>
#include <shlobj.h>
#elif defined(Q_OS_LINUX)
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#endif

namespace ShellOpenWith {

QWidget *ownerWindow(QWidget *owner) { return owner != nullptr ? owner->window() : nullptr; }

bool openWithDialog(QWidget *owner, const QString &path) {
    if (path.isEmpty()) return false;
#ifdef Q_OS_WIN
    OPENASINFO info{};
    info.pcszFile = reinterpret_cast<LPCWSTR>(path.utf16());
    info.pcszClass = nullptr;
    info.oaifInFlags = OAIF_EXEC;
    QWidget *top = ownerWindow(owner);
    const HWND parent = top != nullptr ? reinterpret_cast<HWND>(top->winId()) : nullptr;
    return SHOpenWithDialog(parent, &info) == S_OK;
#else
    Q_UNUSED(owner);
    return QFileInfo::exists(path) && QDesktopServices::openUrl(QUrl::fromLocalFile(path));
#endif
}

void revealPath(const QString &path) {
    const QFileInfo file(path);
    if (path.isEmpty() || !file.exists()) return;
#ifdef Q_OS_WIN
    QProcess::startDetached(QStringLiteral("explorer.exe"),
                            {QStringLiteral("/select,") + QDir::toNativeSeparators(path)});
#else
    const QUrl folder = QUrl::fromLocalFile(file.absolutePath());
#ifdef Q_OS_LINUX
    const auto bus = QDBusConnection::sessionBus();
    if (bus.isConnected()) {
        auto request = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.FileManager1"),
                                                       QStringLiteral("/org/freedesktop/FileManager1"),
                                                       QStringLiteral("org.freedesktop.FileManager1"),
                                                       QStringLiteral("ShowItems"));
        request << QStringList{QUrl::fromLocalFile(file.absoluteFilePath()).toString(QUrl::FullyEncoded)}
                << QString();
        auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(request, 2000), QCoreApplication::instance());
        QObject::connect(watcher, &QDBusPendingCallWatcher::finished, watcher,
                         [folder](QDBusPendingCallWatcher *finished) {
            const QDBusPendingReply<> reply = *finished;
            if (reply.isError()) QDesktopServices::openUrl(folder);
            finished->deleteLater();
        });
        return;
    }
#endif
    QDesktopServices::openUrl(folder);
#endif
}

}  // namespace ShellOpenWith
