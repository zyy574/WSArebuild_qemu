// 文件共享（P0-文件系统共享-方案）：宿主 FileService（127.0.0.1:17007）+
// fileShare 配置模型（settings.json 的 fileShare 对象）。
// 协议 v1：u32 LE 长度帧 + body = u8 kind(0x01 CTRL JSON / 0x02 DATA) + payload。
// 与 Engine worker / Agent / AmHelper 完全独立，仅依赖 common / ipc / json。
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "json.h"

namespace p0 {

// ---- 配置模型（settings.json: fileShare）----
struct SharePresetCfg {
    bool enabled = false;
    std::string mode = "ro";  // "ro" | "rw"
};
struct ShareCustomCfg {
    bool enabled = false;
    std::string name;      // UTF-8，空则用目录名
    std::string hostPath;  // UTF-8 宿主绝对路径
    std::string mode = "ro";
};
struct FileShareConfig {
    bool enabled = true;        // 总开关（默认开：下载默认开）
    bool recycleBin = true;     // 删除走 Windows 回收站
    bool debugLog = false;      // 日志记录完整路径
    SharePresetCfg downloads;   // 默认 {true, "rw"}
    SharePresetCfg documents;   // 默认 {false, "ro"}
    SharePresetCfg pictures;
    SharePresetCfg music;
    SharePresetCfg videos;
    ShareCustomCfg custom;
};

FileShareConfig DefaultFileShareConfig();
FileShareConfig FileShareConfigFromJson(const Json& fileShareObj);
Json FileShareConfigToJson(const FileShareConfig& c);

// 固定预设表（顺序 = downloads, documents, pictures, music, videos）
struct SharePresetInfo {
    const char* id;        // "downloads" ...
    const char* name;      // 显示名（UTF-8）
    const char* guestPath; // 挂载点（仅 p0fsd 用）
    const char* defMode;   // "rw" | "ro"
    const char* envSub;    // 测试用子目录名（P0MGR_SHARE_TEST_BASE 下）
    int knownFolder;       // FOLDERID_* 枚举值（见 files.cpp）
};
size_t SharePresetCount();
const SharePresetInfo& SharePresetAt(size_t i);
// 按已知文件夹解析预设宿主路径（失败返回空串；P0MGR_SHARE_TEST_BASE 覆盖）
std::wstring ResolveSharePresetPath(size_t presetIndex);
// 自定义目录合法性：拒绝盘符根 / 用户目录根 / 其祖先；空串或非法返回 false
bool ShareValidateCustomDir(const std::wstring& path);

// 运行时 root 表（只含已启用且目录有效项）
struct ShareRoot {
    std::string id;
    std::string name;
    std::wstring hostPath;
    std::string mode;  // "ro" | "rw"
};
std::vector<ShareRoot> BuildShareRoots(const FileShareConfig& cfg);

// ---- 纯函数（自测用）----
// 相对路径校验：通过返回 ""，否则 "bad_name"（allowEmpty 时 "" / "/" 视为根）
std::string ShareValidateRel(const std::string& rel, bool allowEmpty);
// finalLower 是否位于 rootLower 之内（忽略大小写、均不含尾反斜杠）
bool ShareContains(const std::wstring& rootFinal, const std::wstring& finalPath);
// Win32 错误码 → 协议错误码
std::string ShareErrno(unsigned long winerr);

// ---- 服务 ----
void StartFileService();                          // 幂等；总开关关闭 / P0MGR_FILES=0 时不监听
void StopFileService();                           // 停监听、关所有连接/句柄
void SetFileShareConfig(const FileShareConfig& c);  // 热更新：root 表/开关；token 进程内不变
FileShareConfig GetFileShareConfig();
std::string ShareToken();     // 32 位 hex（首次调用时生成；P0MGR_SHARE_TOKEN 覆盖）
std::string NewShareToken();  // 生成新 token（rand_s，32 hex）

}  // namespace p0