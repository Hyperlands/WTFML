#include "RegionPolicy.hpp"

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

bool RegionPolicy::restricted() {
    // 进程内固定同一结果，避免设置页与异步下载任务在运行中途切换规则。
    static const bool restrictedRegion = [] {
#ifdef Q_OS_WIN
        wchar_t country[8]{};
        if (GetUserDefaultGeoName(country, 8) > 0) {
            return restrictedFor(QStringView(country));
        }
        return true;
#elif defined(Q_OS_LINUX)
        // 按 POSIX 优先级读取地址地区，不使用界面语言、时区或网络定位。
        for (const auto *key : {"LC_ALL", "LC_ADDRESS", "LANG"}) {
            const QString locale = qEnvironmentVariable(key);
            if (!locale.isEmpty()) return restrictedForLocale(locale);
        }
        return true;
#else
        return true;
#endif
    }();
    return restrictedRegion;
}
