#include "InstanceExport.hpp"
#include "ModpackExport.hpp"
#include <QCoreApplication>

#include "util/AppPaths.hpp"
#include "util/ZipUtil.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

namespace InstanceExport {
namespace {
bool isLinked(const QFileInfo &info) {
    return info.isSymLink() || info.isJunction();
}

// 只带回 preserveMultiMCSource 保存的三类文件。目录链接和文件链接都不能指向实例外。
bool appendPackSource(const QDir &instance, QList<ZipUtil::ZipSource> &sources) {
    const QDir source(instance.filePath(QStringLiteral(".wtfml/pack-source")));
    const QFileInfo pack(source.filePath(QStringLiteral("mmc-pack.json")));
    if (isLinked(QFileInfo(instance.filePath(QStringLiteral(".wtfml")))) ||
        isLinked(QFileInfo(source.absolutePath())) || isLinked(pack) || !pack.isFile()) return false;
    sources.append({pack.fileName(), pack.absoluteFilePath()});
    const QFileInfo cfg(source.filePath(QStringLiteral("instance.cfg")));
    if (!isLinked(cfg) && cfg.isFile()) sources.append({cfg.fileName(), cfg.absoluteFilePath()});
    QList<QFileInfo> pending{QFileInfo(source.filePath(QStringLiteral("patches")))};
    while (!pending.isEmpty()) {
        const QFileInfo dir = pending.takeLast();
        if (isLinked(dir) || !dir.isDir()) continue;
        const auto children = QDir(dir.absoluteFilePath()).entryInfoList(
            QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden, QDir::Name);
        for (const auto &entry : children) {
            if (isLinked(entry)) continue;
            if (entry.isDir()) pending.append(entry);
            else if (entry.isFile()) sources.append({source.relativeFilePath(entry.absoluteFilePath()),
                                                     entry.absoluteFilePath()});
        }
    }
    return true;
}

QString loaderUid(const QString &key) {
    if (key == QLatin1String("fabric")) return QStringLiteral("net.fabricmc.fabric-loader");
    if (key == QLatin1String("forge")) return QStringLiteral("net.minecraftforge");
    if (key == QLatin1String("neoforge")) return QStringLiteral("net.neoforged");
    if (key == QLatin1String("quilt")) return QStringLiteral("org.quiltmc.quilt-loader");
    return {};
}
}  // namespace

Result exportInstance(const QString &instanceId, const QString &gameVersion,
                      const QString &loaderKey, const QString &loaderVersion,
                      const QString &displayName, bool customLaunch, const QString &targetZip) {
    Result result;
    const QDir instance(AppPaths::versionDir(instanceId));
    if (!instance.exists()) {
        result.problem = QCoreApplication::translate("InstanceExport", "未找到实例目录：%1").arg(instance.absolutePath());
        return result;
    }
    if (gameVersion.trimmed().isEmpty()) {
        result.problem = QCoreApplication::translate("InstanceExport", "无法识别实例的原版游戏版本，未生成 mmc-pack.json。");
        return result;
    }
    ModpackExport::IncludeOptions options;
    options.countSkippedFiles = false;
    const auto game = ModpackExport::collectInstanceFiles(instance.absolutePath(), options);
    if (!game.problem.isEmpty()) {
        result.problem = game.problem;
        return result;
    }
    QList<ZipUtil::ZipSource> sources;
    QTemporaryDir staging;
    if (!staging.isValid()) {
        result.problem = QCoreApplication::translate("InstanceExport", "无法创建导出临时目录。");
        return result;
    }
    // 导入时留过原包身份（MultiMC/Prism 的 patches）就原样带回去：特殊启动配置
    // （lwjgl3ify 那类）只有这样才保得住；没有才退回合成的 mmc-pack.json。
    const bool preservesSource = appendPackSource(instance, sources);
    if (!preservesSource) {
        QJsonArray components;
        components.append(QJsonObject{{QStringLiteral("uid"), QStringLiteral("net.minecraft")},
                                      {QStringLiteral("version"), gameVersion}});
        const QString uid = loaderUid(loaderKey);
        if (!uid.isEmpty() && !loaderVersion.trimmed().isEmpty()) {
            components.append(QJsonObject{{QStringLiteral("uid"), uid},
                                          {QStringLiteral("version"), loaderVersion}});
        }
        const QJsonObject pack{{QStringLiteral("formatVersion"), 1},
                               {QStringLiteral("components"), components}};
        const QString packPath = staging.filePath(QStringLiteral("mmc-pack.json"));
        QFile packFile(packPath);
        const QByteArray packBytes = QJsonDocument(pack).toJson();
        if (!packFile.open(QIODevice::WriteOnly)
            || packFile.write(packBytes) != packBytes.size() || !packFile.flush()) {
            result.problem = QCoreApplication::translate("InstanceExport", "无法写入 mmc-pack.json。");
            return result;
        }
        packFile.close();
        const QString cfgPath = staging.filePath(QStringLiteral("instance.cfg"));
        QFile cfgFile(cfgPath);
        const QByteArray cfgBytes = QStringLiteral("InstanceType=OneSix\nname=%1\n").arg(displayName).toUtf8();
        if (!cfgFile.open(QIODevice::WriteOnly)
            || cfgFile.write(cfgBytes) != cfgBytes.size() || !cfgFile.flush()) {
            result.problem = QCoreApplication::translate("InstanceExport", "无法写入 instance.cfg。");
            return result;
        }
        cfgFile.close();
        sources.append({QStringLiteral("mmc-pack.json"), packPath});
        sources.append({QStringLiteral("instance.cfg"), cfgPath});
    }
    qint64 bytes = 0;
    for (const auto &file : game.files) {
        sources.append({QStringLiteral(".minecraft/") + file.path, instance.filePath(file.path)});
        bytes += file.size;
    }
    QString error;
    if (!ZipUtil::createZip(targetZip, sources, &error)) {
        result.problem = error.isEmpty() ? QCoreApplication::translate("InstanceExport", "打包失败。") : error;
        return result;
    }
    result.ok = true;
    result.files = sources.size();
    result.bytes = bytes;
    if (customLaunch && !preservesSource) {
        result.warning = QCoreApplication::translate("InstanceExport", "实例修改了主类或 JVM 参数。Prism / MultiMC 能识别导出的包，但可能缺少这些启动配置并导致启动失败。建议分发原整合包。");
    } else if (bytes > 1024LL * 1024 * 1024) {
        result.warning = QCoreApplication::translate("InstanceExport", "实例超过 1 GB，导出和导入需要较长时间。接收方须使用兼容的 Java 版本，并预留足够内存和磁盘空间。");
    }
    return result;
}

}  // namespace InstanceExport

