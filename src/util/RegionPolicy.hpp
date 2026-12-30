#pragma once

#include <QCoreApplication>
#include <QStringView>
#include <QUrl>

namespace RegionPolicy {

// Windows 的“国家或地区”独立于显示语言和区域格式。未设置、数字区域码和读取失败均受限。
inline bool restrictedFor(QStringView country) {
    return country.compare(u"CN", Qt::CaseInsensitive) != 0;
}

#ifdef Q_OS_LINUX
/// POSIX 区域设置只取显式地区，不根据语言推断。忽略编码与修饰符。
inline bool restrictedForLocale(QStringView locale) {
    locale = locale.left(locale.indexOf(u'@') < 0 ? locale.size() : locale.indexOf(u'@'));
    locale = locale.left(locale.indexOf(u'.') < 0 ? locale.size() : locale.indexOf(u'.'));
    const auto separator = locale.indexOf(u'_');
    return separator <= 0 || restrictedFor(locale.mid(separator + 1));
}
#endif

/// 启动时确定的策略，供账号、下载和外部链接共用。更改系统地区后重启启动器生效。
bool restricted();

inline bool matchesDomain(QStringView name, QLatin1StringView domain) {
    // QUrl 对主机名做了大小写规范化。绝对域名可带结尾的点，子域必须以点分隔。
    if (name.endsWith(u'.')) name.chop(1);
    return name == domain || (name.size() > domain.size() && name.endsWith(domain) &&
                              name.at(name.size() - domain.size() - 1) == u'.');
}

/// 旧任务、版本清单和地址覆盖可能已经写进了镜像 URL。
inline bool blocksMirror(const QUrl &url) {
    if (!restricted()) return false;
    const QString host = url.host();
    return matchesDomain(host, QLatin1String("bmclapi2.bangbang93.com")) ||
           matchesDomain(host, QLatin1String("mcimirror.top")) ||
           matchesDomain(host, QLatin1String("maven.creeperhost.net")) ||
           matchesDomain(host, QLatin1String("mirrors.tuna.tsinghua.edu.cn"));
}

inline bool blocksMirror(const QString &address) {
    return restricted() && !address.isEmpty() && blocksMirror(QUrl(address));
}

inline QString mirrorUnavailable() {
    return QCoreApplication::translate("RegionPolicy", "当前地区不使用镜像源，请改用官方地址。");
}

inline bool blocksMcmod(const QUrl &url) {
    return restricted() && matchesDomain(url.host(), QLatin1String("mcmod.cn"));
}

}  // namespace RegionPolicy
