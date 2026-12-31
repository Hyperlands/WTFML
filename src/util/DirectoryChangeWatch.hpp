#pragma once

#include <QByteArrayView>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QTimer>

#include <functional>
#include <utility>

/// 轻量目录/文件变动监听：用短周期元数据快照替代 Windows 上的 `QFileSystemWatcher`。
///
/// Windows 的 `QFileSystemWatcher` 会通过 `FindFirstChangeNotificationW` 长期持有目录句柄，
/// 导致自身进程或其他工具重命名 `versions/`、删除/回收实例目录时触发 `ERROR_SHARING_VIOLATION`
/// （`0x80270021`）。改为按需枚举并立即关闭句柄后，不持有任何常驻目录锁，同时保留外部增删改
/// 触发防抖刷新的能力。
class DirectoryChangeWatch final : public QObject {
public:
    DirectoryChangeWatch(QObject *parent, std::function<void()> changed)
        : QObject(parent), m_changed(std::move(changed)) {
        m_poll.setInterval(500);
        m_debounce.setSingleShot(true);
        m_debounce.setInterval(350);
        connect(&m_poll, &QTimer::timeout, this, [this] { checkChanges(); });
        connect(&m_debounce, &QTimer::timeout, this, [this] {
            m_signature = snapshot();
            if (m_changed) m_changed();
        });
    }

    void setPaths(const QStringList &paths) {
        QStringList normalized;
        QSet<QString> seen;
        for (const QString &raw : paths) {
            if (raw.isEmpty()) continue;
            const QString cleaned = QDir::cleanPath(raw);
            if (seen.contains(cleaned)) continue;
            seen.insert(cleaned);
            normalized.append(cleaned);
        }
        if (normalized != m_paths) m_debounce.stop();
        m_paths = std::move(normalized);
        m_signature = snapshot();
        if (m_paths.isEmpty()) {
            m_poll.stop();
        } else if (!m_poll.isActive()) {
            m_poll.start();
        }
    }

private:
    void checkChanges() {
        const QByteArray current = snapshot();
        if (current == m_signature) return;
        m_signature = current;
        m_debounce.start();
    }

    QByteArray snapshot() const {
        QCryptographicHash hash(QCryptographicHash::Sha1);
        const auto feedText = [&hash](const QString &text) {
            const QByteArray utf8 = text.toUtf8();
            hash.addData(utf8);
            hash.addData(QByteArrayView("\0", 1));
        };
        const auto feedInt = [&hash](qint64 value) {
            hash.addData(QByteArrayView(reinterpret_cast<const char *>(&value), sizeof(value)));
        };
        for (const QString &path : m_paths) {
            QFileInfo info(path);
            feedText(path);
            if (!info.exists() || info.isSymLink() || info.isJunction()) {
                hash.addData(QByteArrayView("M", 1));
                continue;
            }
            if (info.isDir()) {
                hash.addData(QByteArrayView("D", 1));
                feedInt(info.lastModified().toMSecsSinceEpoch());
                const QFileInfoList entries =
                    QDir(path).entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot, QDir::Name);
                feedInt(entries.size());
                for (const QFileInfo &entry : entries) {
                    feedText(entry.fileName());
                    feedInt(entry.isDir() ? -1 : entry.size());
                    feedInt(entry.lastModified().toMSecsSinceEpoch());
                }
            } else {
                hash.addData(QByteArrayView("F", 1));
                feedInt(info.size());
                feedInt(info.lastModified().toMSecsSinceEpoch());
            }
        }
        return hash.result();
    }

    QTimer m_poll;
    QTimer m_debounce;
    std::function<void()> m_changed;
    QStringList m_paths;
    QByteArray m_signature;
};
