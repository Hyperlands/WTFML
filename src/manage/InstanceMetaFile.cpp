#include "manage/InstanceMetaFile.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QJsonValue>
#include <QSaveFile>
#include <QThread>
#include <algorithm>

namespace InstanceMetaFile {
namespace {
constexpr int historyLimit = 20;
constexpr int mergeWindowMs = 10000;

QStringList checkedCategories(const QJsonArray &values) {
    static const QStringList keys{QStringLiteral("memory"), QStringLiteral("java"),
        QStringLiteral("arguments"), QStringLiteral("window"), QStringLiteral("appearance")};
    if (values.isEmpty() || values.size() > keys.size()) return {};
    QStringList result;
    for (const auto &key : keys) {
        if (values.contains(key)) result.append(key);
    }
    // 重复项、未知值及混入的对象都拒绝，旧记录重新写入时也不带出原始内容。
    return result.size() == values.size() ? result : QStringList{};
}

/// 版本号在报错里怎么给人看：数字照原样（2、1.5、0），字符串带引号，别的说"非数字"。
QString describeVersion(const QJsonValue &value) {
    if (value.isDouble()) return QString::number(value.toDouble(), 'g', 17);
    if (value.isString()) return QStringLiteral("「%1」").arg(value.toString());
    return QCoreApplication::translate("InstanceMetaFile", "非数字");
}
} // namespace

QList<SettingsChange> recentSettingsChanges(const QJsonObject &meta) {
    QList<SettingsChange> changes;
    const auto entries = meta.value(QLatin1String(kSettingsHistoryKey)).toArray();
    const auto now = QDateTime::currentDateTimeUtc();
    for (int i = 0; i < entries.size() && i < historyLimit; ++i) {
        const auto entry = entries.at(i).toObject();
        if (entry.size() != 2) continue;
        const auto stamp = entry.value("at").toString();
        if (stamp.size() != 24 || !stamp.endsWith(QLatin1Char('Z'))) continue;
        const auto at = QDateTime::fromString(stamp, Qt::ISODateWithMs);
        if (!at.isValid() || at.toMSecsSinceEpoch() <= 0 || at > now ||
            at.toString(Qt::ISODateWithMs) != stamp) continue;
        const auto categories = checkedCategories(entry.value("categories").toArray());
        if (!categories.isEmpty()) changes.append(SettingsChange{at, categories});
    }
    std::stable_sort(changes.begin(), changes.end(),
                     [](const auto &a, const auto &b) { return a.at > b.at; });
    return changes;
}

void addSettingsChange(const QJsonObject &current, QJsonObject &fields, const QStringList &categories,
                       const QDateTime &at) {
    if (categories.isEmpty() || !at.isValid() || at.toMSecsSinceEpoch() <= 0 ||
        at > QDateTime::currentDateTimeUtc() || fieldsAlreadyEqual(current, fields)) return;
    const auto keys = checkedCategories(QJsonArray::fromStringList(categories));
    if (keys.isEmpty()) return;
    QJsonArray entries;
    const auto append = [&entries](const QDateTime &time, const QStringList &names) {
        entries.append(QJsonObject{{"at", time.toUTC().toString(Qt::ISODateWithMs)},
                                   {"categories", QJsonArray::fromStringList(names)}});
    };
    append(at, keys);
    for (const auto &old : recentSettingsChanges(current)) {
        if (entries.size() >= historyLimit) break;
        if (old.categories == keys && old.at <= at && old.at.msecsTo(at) <= mergeWindowMs) continue;
        append(old.at, old.categories);
    }
    fields.insert(QLatin1String(kSettingsHistoryKey), entries);
}

QJsonObject read(const QString &path, Status *statusOut) {
    if (statusOut != nullptr) *statusOut = Status::Missing;

    QFile file(path);
    if (!file.exists()) {
        // 绝大多数版本没有这个文件，不是异常，也别打日志 —— refreshInstalledVersions()
        // 会对着每个已安装版本调一次，打日志就是刷屏。
        return QJsonObject();
    }
    const auto unreadable = [statusOut] {
        if (statusOut != nullptr) *statusOut = Status::Unreadable;
        return QJsonObject();
    };
    if (!file.open(QIODevice::ReadOnly) || file.size() > kSizeLimit) {
        qWarning() << "Version metadata exists but cannot be read:" << path;
        return unreadable();
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    file.close();
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        // 手写的文件写错格式很常见。整个文件当没有，但不静默 —— 这是用户手写的，
        // 不告诉他写错了他会一直以为生效了。
        qWarning() << "Failed to parse version metadata" << path << ":" << parseError.errorString();
        return unreadable();
    }

    const QJsonObject object = document.object();
    const QJsonValue version = object.value(QString::fromLatin1(kSchemaKey));
    if (!version.isUndefined() && !(version.isDouble() && version.toDouble() == double(kSchemaVersion))) {
        // 内容照常给出去（读侧不该因为一个版本号就看不见自己的显示名），但要吭声：
        // 这多半是更新的启动器写的，用户该知道老版本不会再改它。
        qWarning() << "Version metadata has an unknown schema version" << path << version;
        if (statusOut != nullptr) *statusOut = Status::BadVersion;
        return object;
    }

    if (statusOut != nullptr) *statusOut = Status::Ok;
    return object;
}

bool mergeWrite(const QString &path, const QJsonObject &fields, QString *errorOut) {
    const auto refuse = [errorOut](const QString &why) {
        if (errorOut != nullptr) *errorOut = why;
        return false;
    };

    Status status = Status::Missing;
    QJsonObject merged = read(path, &status);
    if (status == Status::Unreadable) {
        // 往一份读不懂的内容上合并 = 把用户手写的部分丢掉。宁可这次不写。
        return refuse(QCoreApplication::translate(
                          "InstanceMetaFile",
                          "无法读取 %1（无法打开、内容损坏或文件过大）。"
                          "为避免覆盖已有内容，未作修改。")
                          .arg(path));
    }
    if (status == Status::BadVersion) {
        return refuse(QCoreApplication::translate(
                          "InstanceMetaFile", "%1 的格式版本为 %2，当前启动器仅支持 %3，未作修改。")
                          .arg(path, describeVersion(merged.value(QString::fromLatin1(kSchemaKey))),
                               QString::number(kSchemaVersion)));
    }

    for (auto it = fields.constBegin(); it != fields.constEnd(); ++it) {
        if (it.value().isNull() || it.value().isUndefined()) {
            merged.remove(it.key());
        } else {
            merged.insert(it.key(), it.value());
        }
    }
    // 版本号最后盖：调用方就算在 fields 里写了它，也写不出一个我们不认识的版本。
    merged.insert(QString::fromLatin1(kSchemaKey), kSchemaVersion);

    // 目录理论上一定在（扫描是先认 jar 的），但重命名 / 复制 / 升级那几条路会在目录
    // 刚建好时调过来，建不出来就没什么好写的了。
    const QString directory = QFileInfo(path).absolutePath();
    if (!QDir().mkpath(directory)) {
        return refuse(QCoreApplication::translate("InstanceMetaFile", "无法创建目录 %1。")
                          .arg(QDir::toNativeSeparators(directory)));
    }

    // QSaveFile：先写同目录的临时文件、commit() 时才改名覆盖。断电或崩溃只会留下
    // "旧内容完好"，绝不会留下半截 JSON —— 这个文件坏掉的后果是那个实例的显示名和
    // 参数整体失效，比"这次没写成"糟得多。
    //
    // 缩进输出：这是用户会拿记事本打开看的文件，紧排一行没法读。代价是重写会把
    // 用户原来的排版统一掉，可以接受。
    QByteArray bytes = QJsonDocument(merged).toJson(QJsonDocument::Indented);
    if (bytes.size() > kSizeLimit && fields.value(QLatin1String(kSettingsHistoryKey)).isArray()) {
        // 已接近上限的手写文件可压缩空白，不能为写入新记录挤掉原有设置。
        bytes = QJsonDocument(merged).toJson(QJsonDocument::Compact);
    }
    if (bytes.size() > kSizeLimit) {
        return refuse(QCoreApplication::translate("InstanceMetaFile", "%1 的内容超过大小上限，未作修改。")
                          .arg(path));
    }
    bool openFailed = false;
    QString lastError;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (attempt > 0) {
            QThread::msleep(30);
        }
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly)) {
            openFailed = true;
            lastError = file.errorString();
            continue;
        }
        openFailed = false;
        if (file.write(bytes) == bytes.size() && file.commit()) {
            return true;
        }
        lastError = file.errorString();
    }
    qWarning() << "InstanceMetaFile::mergeWrite failed:" << path << lastError;
    if (openFailed) {
        return refuse(QCoreApplication::translate("InstanceMetaFile", "无法写入 %1。").arg(path));
    }
    return refuse(QCoreApplication::translate("InstanceMetaFile", "写入 %1 失败。").arg(path));
}

bool fieldsAlreadyEqual(const QJsonObject &current, const QJsonObject &fields) {
    for (auto it = fields.constBegin(); it != fields.constEnd(); ++it) {
        const QJsonValue have = current.value(it.key());
        // null / undefined = "删掉这个键"：盘上本来没有才算相等。
        if (it.value().isNull() || it.value().isUndefined()) {
            if (!have.isUndefined() && !have.isNull()) {
                return false;
            }
            continue;
        }
        // 对象 / 数组也是深层比较（`QJsonValue::operator==`）；数字/字符串/布尔直接比，
        // 类型不同（`1` 与 `"1"`）一定不等。
        if (have != it.value()) {
            return false;
        }
    }
    return true;
}
} // namespace InstanceMetaFile
