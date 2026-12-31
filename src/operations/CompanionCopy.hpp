/**
 * @file CompanionCopy.hpp
 * @brief 配套副本的只读预览、暂存和发布。所有路径都相对于已选实例。
 */
#pragma once

#include "operations/CompanionMods.hpp"
#include "manage/InstanceIconLookup.hpp"
#include <QMap>
#include <QSet>
#include <QStringList>
#include <QTemporaryDir>
#include <atomic>
#include <memory>

namespace CompanionCopy {

struct Preview {
    QString root;
    bool targetIsServer = false;
    QList<CompanionMods::Entry> mods;
    QMap<QString, QByteArray> checksums;
    QStringList worlds;
    bool hasConfig = false;
    QString problem;
};

struct Selection {
    QSet<QString> mods;
    QString world;
    bool config = false;
};

struct Prepared {
    std::shared_ptr<QTemporaryDir> stage;
    int skippedConfigs = 0;
    QString problem;
};

/// 扫描和复制在工作线程运行，不访问主窗口或当前游戏目录设置。
Preview inspect(const QString &source, const QString &loader, bool targetIsServer,
                const std::atomic_bool &cancelled, const InstanceIconLookup::Options &options = {});
Prepared prepare(const Preview &preview, const Selection &selection, const QString &gameRoot,
                 const std::atomic_bool &cancelled);

/// 独占新建目标。安装期间同名目录被换掉时，禁止给替换后的目录写入文件。
struct Reservation {
    QString target;
    QString marker;
    bool ownsTarget() const;
    QString reserve(const QString &path);
    /// 记住本次刚写出的服务端记录，以便检查排队期间有无改动、取消时只移除原样的记录。
    bool rememberServerMeta();
    bool pristine() const;
    QString publish(const Prepared &prepared) const;
    void release() const;

private:
    QByteArray initialServerMeta;
};

} // namespace CompanionCopy
