// Win32 GUI：主窗（ListView 64px 图标 + 状态列）+ 快照窗（BMP + 36px 自绘标题条）。
#pragma once
#include <windows.h>

#include "engine.h"

namespace p0 {

// 创建主窗并进入消息循环；返回退出码
int RunGui(HINSTANCE inst, Engine* eng);

// 供 --launch 转发/单实例判定用
extern const wchar_t* kSelfPipe;   // \\.\pipe\p0mgr
extern const wchar_t* kMutexName;  // Local\P0MgrSingleInstance

}  // namespace p0
