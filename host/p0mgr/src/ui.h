// Win32 GUI：主窗（ListView 64px 图标 + 状态列）+ 快照窗（BMP + 36px 自绘标题条）。
#pragma once
#include <windows.h>

#include "engine.h"

// 主窗口 / 托盘（引擎消息 WM_APP+11..15 见 engine.h）
#define WM_P0_SHOW (WM_APP + 16)
#define WM_P0_TRAY (WM_APP + 17)
#define WM_P0_EXIT_STOP_DONE (WM_APP + 18)
#define WM_P0_HOST_EXIT_DONE (WM_APP + 19)

namespace p0 {

// 创建主窗并进入消息循环；返回退出码
int RunGui(HINSTANCE inst, Engine* eng);

// 供 --launch 转发/单实例判定用
extern const wchar_t* kSelfPipe;   // \\.\pipe\p0mgr
extern const wchar_t* kMutexName;  // Local\P0MgrSingleInstance

}  // namespace p0
