// 快捷方式：IShellLinkW 写 .lnk（桌面 / 开始菜单\P0\）。
#pragma once
#include <string>

namespace p0 {

enum class LinkWhere { Desktop, StartMenu };

// 目标 = 本 exe 全路径；参数 = --launch <pkg>；工作目录 = exe 目录；图标 = data\icons\<pkg>.ico
// 返回生成的 .lnk 全路径（失败返回空）
std::wstring CreateShortcut(LinkWhere where, const std::string& pkg, const std::string& label);

}  // namespace p0
