// APK 安装错误解析（p0mgr 引擎与离线测试共用）。
#pragma once
#include <algorithm>
#include <string>
#include <vector>

#include "common.h"

namespace p0 {

// pm install 的输出经串口控制台回传时，会被 shell 回显和终端折行混入大量
// 无关内容（例如 `{ pm install ... ; } ... cat ...`）。这里只保留 pm 自己
// 的结果行，作为安装错误详情展示给用户。
inline bool LooksLikeSerialEcho(const std::string& line) {
    return line.find("m1.out") != std::string::npos || line.find("__M1END__") != std::string::npos ||
           line.find("p0_pm.log") != std::string::npos || line.find("pm install") != std::string::npos ||
           line.find("console:/") != std::string::npos ||
           (!line.empty() && line[0] == '<');  // 串口折行产生的命令回显残片
}

inline std::string ExtractPmInstallOutput(const std::string& raw) {
    std::vector<std::string> kept;
    bool started = false;
    for (const auto& l : SplitLines(ReplaceAll(raw, "\r", ""))) {
        std::string t = Trim(l);
        if (t.empty() || LooksLikeSerialEcho(t)) continue;
        const bool resultLine = StartsWith(t, "Success") || StartsWith(t, "Failure [") || StartsWith(t, "Failure[") ||
                                t.find("INSTALL_FAILED_") != std::string::npos ||
                                t.find("INSTALL_PARSE_FAILED") != std::string::npos;
        if (resultLine) started = true;
        if (!started) continue;
        if (t == "<") continue;  // 串口折行残片
        if (std::find(kept.begin(), kept.end(), t) == kept.end()) kept.push_back(t);
    }
    if (kept.empty()) {
        // 非典型输出（没有 Success/Failure 前缀）：至少剔掉命令回显再完整保留。
        for (const auto& l : SplitLines(ReplaceAll(raw, "\r", ""))) {
            std::string t = Trim(l);
            if (t.empty() || LooksLikeSerialEcho(t) || t == "<") continue;
            if (std::find(kept.begin(), kept.end(), t) == kept.end()) kept.push_back(t);
        }
    }
    std::string out;
    for (const auto& l : kept) {
        if (!out.empty()) out += "\n";
        out += l;
    }
    return out;
}

inline bool IsPmInstallSuccess(const std::string& raw) {
    for (const auto& l : SplitLines(ReplaceAll(raw, "\r", ""))) {
        if (Trim(l) == "Success") return true;
    }
    return false;
}

inline std::string FormatPmInstallFailure(const std::string& raw) {
    const std::string detail = ExtractPmInstallOutput(raw);
    std::string title = "APK 安装失败";
    std::string cause;
    if (detail.find("INSTALL_FAILED_NO_MATCHING_ABIS") != std::string::npos) {
        title = "APK 安装失败：设备不支持该 APK 的 ABI";
        cause = "该 APK 可能仅包含 32 位 armeabi-v7a 或其他不受支持的原生库；当前 x64 镜像支持 x86_64 与 arm64-v8a，不支持 32 位 ARM 应用。";
    } else if (detail.find("INSTALL_FAILED_INVALID_APK") != std::string::npos) {
        cause = "APK 文件格式或签名无效，系统拒绝安装。";
    } else if (detail.find("INSTALL_FAILED_OLDER_SDK") != std::string::npos) {
        cause = "APK 要求的最低 Android 版本高于当前系统。";
    } else if (detail.find("INSTALL_FAILED_VERSION_DOWNGRADE") != std::string::npos) {
        cause = "已安装版本高于当前 APK，系统拒绝降级安装。";
    } else if (detail.find("INSTALL_FAILED_UPDATE_INCOMPATIBLE") != std::string::npos) {
        cause = "已安装同名应用但签名不一致，需要先卸载旧版本。";
    } else if (detail.find("INSTALL_FAILED_INSUFFICIENT_STORAGE") != std::string::npos) {
        cause = "设备 data 分区空间不足。";
    }
    std::string msg = title + "\n";
    if (!cause.empty()) msg += "\n可能原因：" + cause + "\n";
    msg += "\n系统返回（完整输出）：\n" + (detail.empty() ? "(pm 未返回可读输出)" : detail);
    return msg;
}

}  // namespace p0