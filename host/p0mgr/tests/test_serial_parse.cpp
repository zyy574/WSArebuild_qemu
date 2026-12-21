// BUG-01 回归单测：内核 printk 行识别 + 标记块整数解析（不依赖串口/GUI）。
// 覆盖 v0.5 第一轮 BUG-01：安装 APK 后 `wc -c` 结果被异步内核日志行
// （"[ 5923.063772] ..."）污染，旧逻辑“取第一段数字”把 5923 当成了文件大小。
//
// 构建（cl 环境，输出 tests\build\test_serial_parse.exe）：
//   build_unit_tests.ps1
#include <cstdio>
#include <string>

#include "../src/common.h"
#include "../src/serial.h"

static int g_fail = 0;
static int g_pass = 0;

static void Check(bool ok, const char* name) {
    if (ok) {
        ++g_pass;
        printf("PASS %s\n", name);
    } else {
        ++g_fail;
        printf("FAIL %s\n", name);
    }
}

int main() {
    using p0::IsKernelLogLine;
    using p0::ParseMarkedInt64;
    using p0::ParseMarkedSize;
    using p0::BuildMarkedSizeCmd;

    // ---- IsKernelLogLine ----
    Check(IsKernelLogLine("[  343.107354] KernelSU: newfstatat su->ksud!"), "klog_standard");
    Check(IsKernelLogLine("[    0.000000] Booting Linux on physical CPU 0x0"), "klog_zero_time");
    Check(IsKernelLogLine("  [ 5923.063772] init: Service 'foo' exited"), "klog_indented");
    Check(!IsKernelLogLine("12824576"), "digits_not_klog");
    Check(!IsKernelLogLine("5923"), "bare_number_not_klog");
    Check(!IsKernelLogLine("console:/ $ [  343.107354] x"), "console_prompt_not_klog");
    Check(!IsKernelLogLine("[p0] marker"), "bracket_text_not_klog");
    Check(!IsKernelLogLine("[ 12.34 ] trailing space before bracket"), "space_before_bracket_not_klog");
    Check(!IsKernelLogLine(""), "empty_not_klog");

    // ---- ParseMarkedInt64 / ParseMarkedSize ----
    const char* MB = "__P0SZ_B__";
    const char* ME = "__P0SZ_E__";
    long long v = -1;
    Check(ParseMarkedInt64("__P0SZ_B__\n   12824576\n__P0SZ_E__\n", MB, ME, v) && v == 12824576,
          "parse_plain_trimmed");
    Check(ParseMarkedInt64("junk line\n__P0SZ_B__\n12824576\n__P0SZ_E__\nconsole:/ $ ", MB, ME, v) &&
              v == 12824576,
          "parse_with_noise_around");

    // 真实故障复现：标记块内插入内核日志行（其中含 5923 之类数字）
    const std::string polluted =
        "[  343.107354] KernelSU: newfstatat su->ksud!\n"
        "[  343.110693] KernelSU: faccessat su->ksud!\n"
        "__P0SZ_B__\n"
        "[ 5923.063772] init: Service 'vendor.foo' (pid 123) exited\n"
        "[ 5923.064001] init: processing action (boot)\n"
        "  12824576\n"
        "__P0SZ_E__\n"
        "console:/ $ ";
    Check(ParseMarkedSize(polluted, v) && v == 12824576, "parse_polluted_with_klog_5923");

    // 旧逻辑会误判为 5923；确认现在不会被带偏
    Check(!(ParseMarkedSize(polluted, v) && v == 5923), "not_fooled_by_klog_digits");

    // 缺标记 / 缺结束标记 / 空块 / 多数字行 → 失败，不猜
    Check(!ParseMarkedInt64("5923\n", MB, ME, v), "reject_no_markers");
    Check(!ParseMarkedInt64("__P0SZ_B__\n12824576\n", MB, ME, v), "reject_missing_end");
    Check(!ParseMarkedInt64("__P0SZ_B__\n__P0SZ_E__\n", MB, ME, v), "reject_empty_block");
    Check(!ParseMarkedInt64("__P0SZ_B__\n12824576\n5923\n__P0SZ_E__\n", MB, ME, v), "reject_two_numbers");
    Check(!ParseMarkedInt64("__P0SZ_B__\n12 824 576\n__P0SZ_E__\n", MB, ME, v), "reject_non_pure_digits");
    Check(!ParseMarkedInt64("__P0SZ_B__\n12824576\n__P0SZ_E__\n", "__OTHER_B__", ME, v), "reject_wrong_begin");

    // 标记块内只有内核日志 + 空行，没有数字行 → 失败
    Check(!ParseMarkedInt64("__P0SZ_B__\n[ 5923.063772] init: x\n\n__P0SZ_E__\n", MB, ME, v),
          "reject_klog_only");

    // ---- BuildMarkedSizeCmd：回显的命令行不能包含完整标记字面量 ----
    // （serial.Run 过滤的是含 "m1.out" 的回显行；标记拆分额外保证即便回显残留也不误判）
    std::string cmd = BuildMarkedSizeCmd("wc -c < /data/local/tmp/p0install.apk");
    Check(cmd.find(MB) == std::string::npos && cmd.find(ME) == std::string::npos,
          "cmd_has_no_literal_marker");
    Check(cmd.find("wc -c < /data/local/tmp/p0install.apk") != std::string::npos, "cmd_keeps_expr");
    Check(cmd.find("printf '__P0SZ_%s__\\n' B") == 0, "cmd_starts_with_begin_printf");
    Check(cmd.find("printf '__P0SZ_%s__\\n' E") != std::string::npos, "cmd_ends_with_end_printf");

    // 回显行（含 '%s' 占位）+ 标记块 + 内核日志 混在一起时仍正确
    std::string runOut = "console:/ $ " + cmd + "\n" + polluted;
    Check(ParseMarkedSize(runOut, v) && v == 12824576, "parse_with_cmd_echo_line");

    printf("SUMMARY pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}