// 离线测试：不启动 QEMU，验证 APK 安装错误输出解析与完整展示文本。
#include <cassert>
#include <cstdio>
#include <string>

#include "apk_error.h"

static bool Contains(const std::string& s, const char* needle) {
    return s.find(needle) != std::string::npos;
}

int main() {
    // 真实 x64 安装 CoolApk arm64 APK 时串口返回的典型内容（已脱敏、保留串口回显垃圾）。
    std::string raw =
        "{ pm install -r /data/local/tmp/p0install.apk </dev/null >/data/lo-r /data/local/tmp/p0install.apk </dev/null >/data/lo                         <cal/tmp/p0_pm.log 2>&1; call.apk </dev/null >/data/local/tmp/p0_pm.log 2>&1; c                         <at /data/local/tmp/p0_pm./local/tmp/p0_pm.log 2>&1; cat /data/local/tmp/p0_pm.                         <log ; } </dev/null >/data; cat /data/local/tmp/p0_pm.log ; } </dev/null >/data                         </local/tmp/m1.out 2>&1; cpm.log ; } </dev/null >/data/local/tmp/m1.out 2>&1; c                         <at /data/local/tmp/m1.outata/local/tmp/m1.out 2>&1; cat /data/local/tmp/m1.out                         < 2>/dev/null; echo __M1EN; cat /data/local/tmp/m1.out 2>/dev/null; echo __M1EN                         <D__\r\n"
        "Failure [INSTALL_FAILED_NO_MATCHING_ABIS: INSTALL_FAILED_NO_MATCHING_ABIS: Failed to extract native libraries, res=-113]]\r\n";
    std::string detail = p0::ExtractPmInstallOutput(raw);
    assert(detail == "Failure [INSTALL_FAILED_NO_MATCHING_ABIS: INSTALL_FAILED_NO_MATCHING_ABIS: Failed to extract native libraries, res=-113]]");
    assert(!p0::IsPmInstallSuccess(raw));
    std::string msg = p0::FormatPmInstallFailure(raw);
    assert(Contains(msg, "设备不支持该 APK 的 ABI"));
    assert(Contains(msg, "arm64-v8a"));
    assert(Contains(msg, "32 位"));
    assert(Contains(msg, "完整输出"));
    assert(Contains(msg, "INSTALL_FAILED_NO_MATCHING_ABIS"));
    assert(Contains(msg, "res=-113"));
    assert(!Contains(msg, "p0_pm.log"));
    assert(!Contains(msg, "pm install -r"));

    // 长输出不得截断（旧实现超过 400 字符会加省略号）。
    std::string longReason = "Failure [INSTALL_FAILED_INVALID_APK: ";
    for (int i = 0; i < 60; ++i) longReason += "detail-segment-";
    longReason += "END]";
    std::string rawLong = "{ pm install -r /data/local/tmp/p0install.apk </dev/null >/data/local/tmp/p0_pm.log 2>&1; cat /data/local/tmp/p0_pm.log\n" +
                          longReason + "\n";
    std::string msgLong = p0::FormatPmInstallFailure(rawLong);
    assert(Contains(msgLong, longReason.c_str()));
    assert(Contains(msgLong, "END]"));
    assert(!Contains(msgLong, "…"));

    // 成功输出与其它失败原因分类。
    std::string rawOk = "{ pm install -r /data/local/tmp/p0install.apk </dev/null >/data/local/tmp/p0_pm.log 2>&1; cat /data/local/tmp/p0_pm.log\n"
                        "Success\r\n";
    assert(p0::IsPmInstallSuccess(rawOk));
    assert(p0::ExtractPmInstallOutput(rawOk) == "Success");
    std::string msgOld = p0::FormatPmInstallFailure(
        "{ pm install -r /data/local/tmp/p0install.apk\nFailure [INSTALL_FAILED_OLDER_SDK: Requires newer sdk]\n");
    assert(Contains(msgOld, "最低 Android 版本"));
    assert(Contains(msgOld, "INSTALL_FAILED_OLDER_SDK"));

    // 损坏/非 APK 文件：pm 直接抛 Java 异常栈，不含 Failure[...]，也必须完整保留。
    std::string rawCorrupt =
        "{ pm install -r /data/local/tmp/p0install.apk </dev/null >/data/local/tmp/p0_pm.log 2>&1; cat /data/local/tmp/p0_pm.log\n"
        "Exception occurred while executing 'install':\n"
        "java.lang.IllegalArgumentException: Error: Failed to parse APK file: /data/local/tmp/p0install.apk\n"
        "\tat com.android.server.pm.PackageManagerShellCommand.setParamsSize(PackageManagerShellCommand.java:697)\n"
        "Caused by: java.io.IOException: Failed to load asset path /data/local/tmp/p0install.apk from fd 658\n";
    assert(!p0::IsPmInstallSuccess(rawCorrupt));
    std::string msgCorrupt = p0::FormatPmInstallFailure(rawCorrupt);
    assert(Contains(msgCorrupt, "Exception occurred while executing 'install'"));
    assert(Contains(msgCorrupt, "Failed to parse APK file"));
    assert(Contains(msgCorrupt, "Caused by: java.io.IOException"));
    assert(!Contains(msgCorrupt, "pm install -r"));
    assert(!Contains(msgCorrupt, "p0_pm.log"));

    std::printf("APK_ERROR_SELFTEST_PASS\n");
    return 0;
}