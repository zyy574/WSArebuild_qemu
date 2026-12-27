// p0mgr 公共层：字符串/路径/日志/base64/进程枚举。纯 Win32，无第三方依赖。
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace p0 {

// ---- 字符串 ----
std::string WideToUtf8(const std::wstring& w);
std::wstring Utf8ToWide(const std::string& s);
std::string Trim(const std::string& s);
std::string LowerAscii(std::string s);
bool StartsWith(const std::string& s, const std::string& p);
bool EndsWith(const std::string& s, const std::string& p);
std::vector<std::string> SplitLines(const std::string& s);
std::string ReplaceAll(std::string s, const std::string& from, const std::string& to);

// ---- 串口/内核日志解析辅助（BUG-01） ----
// 内核 printk 行：去掉前导空白后形如 "[  123.456789] ..."（时间戳为 秒.小数）。
// 串口控制台输出里会随时插入这类行；解析命令结果前必须把它们滤掉。
bool IsKernelLogLine(const std::string& line);
// 在标记块 [beginMarker ... endMarker] 之间只接受“唯一一条纯十进制数字行”，
// 其余噪声行（内核日志/空行/非纯数字行）忽略；缺标记、多数字行、非数字 → false。
bool ParseMarkedInt64(const std::string& text, const std::string& beginMarker,
                      const std::string& endMarker, long long& out);

// ---- 宿主 Vulkan 提供方探测 ----
// 兼容包 Vulkan = Microsoft D3DMappingLayers / Doze（设备名 "Microsoft Direct3D12 (...)"）；
// 原生 Vulkan = 其它 Vulkan 驱动（按 loader 枚举设备名或 HKLM Khronos ICD 注册识别）。
// 仅兼容包 Vulkan 需要 host 侧兼容修复（P0_VK_YCBCR_SHIM）；原生 Vulkan 不需要。
struct HostVulkanInfo {
    int devices = 0;        // loader 枚举到的物理设备数
    int compatDevices = 0;
    int nativeDevices = 0;
    bool enumerated = false;  // 是否成功调用 Vulkan loader 完成枚举
    bool compatible = false;  // 存在兼容包提供的 Vulkan（枚举到 Doze 或已安装兼容包）
    bool native = false;      // 存在原生 Vulkan（枚举到非 Doze 设备或注册了 Khronos ICD）
    std::wstring compatIcdPath;            // 兼容包 ICD JSON（D3DMappingLayers\dzn_icd.arm64.json）
    std::vector<std::wstring> nativeIcdPaths;  // HKLM Khronos Drivers 注册且文件存在的原生 ICD JSON
    std::vector<std::wstring> deviceNames;     // loader 枚举到的设备名（展示/诊断）
};
HostVulkanInfo ProbeHostVulkan();
const HostVulkanInfo& HostVulkan();  // 进程内缓存（首次调用探测）

// 设置里 vulkanIcd 的取值：L"compat" = 兼容包 Doze ICD；L"native" = 原生（系统默认加载器）；
// L"auto" = 不强制，交给系统 Vulkan loader；其它非空值 = 原生 ICD JSON 的完整路径。
std::wstring DefaultVulkanIcdSelection(const HostVulkanInfo& info);
std::wstring ResolveVulkanIcdPath(const HostVulkanInfo& info, const std::string& setting);
bool VulkanIcdSelectionIsCompat(const HostVulkanInfo& info, const std::string& setting);

// ---- 文件 ----
bool ReadFileAll(const std::wstring& path, std::string& out);
bool WriteFileAll(const std::wstring& path, const void* data, size_t n);
bool WriteFileAll(const std::wstring& path, const std::string& s);
bool FileExists(const std::wstring& path);
bool EnsureDir(const std::wstring& path);
bool DeleteFileIfExists(const std::wstring& path);

// ---- 路径（exe 相对，树内可移植） ----
std::wstring ExeDir();
std::wstring ExePath();
std::wstring FindPortableRoot();  // 向上寻找 wsarebuild.json；无则空
std::wstring DataDir();   // portable root\data；否则 <exeDir>\data
std::wstring IconDir();   // <data>\icons
std::wstring LogDir();    // portable root\logs；否则 <exeDir>\logs
std::wstring SnapDir();   // portable root\snaps；否则 <exeDir>\snaps
std::wstring CatalogPath();  // <data>\catalog.json
std::wstring LogPath();      // <logs>\p0mgr.log

// ---- 本机默认配置（便携发行默认值） ----
struct HostCpuTopology {
    int pCores = 0;         // P 核（性能核）物理核心数；非异构机型=物理核心总数
    int eCores = 0;         // E 核（能效核）物理核心数
    int lpeCores = 0;       // LPE 核（低功耗能效核）物理核心数
    int htThreads = 0;      // 超线程额外逻辑线程数（SMT 线程）
    int physicalCores = 0;  // 物理核心总数
    int logicalCores = 0;   // 逻辑处理器总数
};
HostCpuTopology GetHostCpuTopology();
int HostTotalMemMb();
int HostPhysicalCoreCount();
int HostPCoreCount();       // 异构取最高 EfficiencyClass 核心数；非异构=物理核心数
int HostDefaultMemMb();     // <=16G 取一半；>16G 取 8G
int HostDefaultCpuCores();  // P 核数，上限 6
int HostDefaultECores();    // E 核默认数：min(4, 本机 E 核总数)；非异构为 0
// 冷启脚本：从 exe 目录向上找 ..\api36\launch-36-s3f.ps1（bin\x64 布局与根布局皆可）
std::wstring ResolveLaunchScript();

// ---- 日志 ----
bool LogEnabled();
void SetLogEnabled(bool on);                 // 管理器全局日志开关（默认关；LogInitFile 强制开）
void LogInit();
void LogInitFile(const std::wstring& path);  // 指定日志文件（mock 用，须在首次 Logf 前）
void Logf(const char* fmt, ...);
void LogLine(const std::string& s);

// ---- base64 ----
std::string Base64Encode(const void* data, size_t n);
bool Base64Decode(const std::string& in, std::vector<unsigned char>& out);

// ---- 时间 ----
uint64_t NowMs();

// ---- 环境 ----
std::string EnvStr(const char* name, const char* defv);
int EnvInt(const char* name, int defv);
bool EnvFlag(const char* name);
// 载入 <exeDir>\data\env.txt 中的 KEY=VALUE 作为默认环境（已存在的环境变量优先，不覆盖）。
void LoadEnvDefaults();

// 提权前缀：env P0MGR_SU_PREFIX（默认 "su 0"，与历史行为逐字节一致）。
// KernelSU 分支可设为 "/data/adb/ksu/bin/su 0"（KSU su 与 AOSP su 同语法
// `su 0 <cmd...>`，见 ksu su.rs）；若内核 sucompat 已生效，裸 "su 0" 亦可。
std::string SuPrefix();

// ---- 进程 ----
bool IsProcessRunningName(const std::wstring& substrLower);   // 映像名包含
std::wstring ProcessCommandLine(DWORD pid);
bool IsM1ConsoleRunning(int port);   // 仅当该脚本的 --port 与我们相同才算占用
bool IsQemuRunning();
std::vector<DWORD> FindQemuPids();  // 本机实例：命令行含 api36/run-p0 的 qemu-system 进程
bool IsPidAlive(DWORD pid);

// ---- 杂项 ----
void MessageBoxInfo(const std::wstring& text);
void MessageBoxErr(const std::wstring& text);

}  // namespace p0
