/**
 * @file ShellOpenWith.hpp
 * @brief 将本地文件交给桌面打开或定位。
 *
 * Windows 交由「打开方式」对话框，Linux 交由桌面默认应用。
 */
#pragma once

#include <QString>

class QWidget;

namespace ShellOpenWith {

/// 系统对话框要挂在哪个 HWND 上：永远是 `owner` 的顶层窗。别对子控件调 `winId()`：Qt 会把它和
/// 它所有的祖先都变成原生子窗口，一块子 HWND 盖住整个客户区，顶部拖动条的 HTCAPTION 到不了顶层窗，
/// 窗口就拖不动（见 `WindowChrome.hpp`）。
QWidget *ownerWindow(QWidget *owner);

/// @return 系统接受了打开请求，Windows 用户取消选择时返回 false。
bool openWithDialog(QWidget *owner, const QString &path);

/// 在系统文件管理器中定位文件。桌面缺少定位服务时打开所在目录。
void revealPath(const QString &path);

}  // namespace ShellOpenWith
