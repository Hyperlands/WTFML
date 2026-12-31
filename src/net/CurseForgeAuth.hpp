/**
 * @file CurseForgeAuth.hpp
 * @brief 个人密钥只交给 CurseForge 官方接口，镜像和测试地址均匿名访问。
 */
#pragma once

#include <QUrl>

namespace CurseForgeAuth {

/// 选源可能在网关出错后切到镜像。发请求前核对实际目的地，不能按「填过密钥」判断。
inline bool allowsKey(const QUrl &url) {
    return url.isValid() && url.scheme() == QLatin1String("https") &&
           url.host() == QLatin1String("api.curseforge.com") && url.port(443) == 443 &&
           url.userInfo().isEmpty() && !url.hasFragment();
}

}  // namespace CurseForgeAuth
