/*
 * P0 ARM64 port (M3): minimal emu logging implementation for aarch64.
 *
 * include/aemu/base/logging/Log.h declares the emulator logging entry
 * points (__emu_log_print_str, getMinLogLevel) as dllimport; on x86_64
 * they are satisfied by the official libandroid-emu-base-logging.dll
 * import lib. There is no arm64 build of that DLL, so - as the only
 * consumer (hw/misc/DmaMap.cpp via the dprint/dinfo macros) needs just
 * these two symbols - provide them here, linked only on aarch64
 * (see hw/misc/meson.build). Semantics mirror the official defaults:
 * messages go to stderr as "TAG: file:line: msg", default minimum
 * level is INFO, FATAL terminates the process after printing.
 */
#define LOGGING_API_SHARED 1

/* Only LogSeverity.h: including the full Log.h here would pull in the
 * android::base::LogStream/LogstreamBuf inline methods, whose
 * out-of-line parts live in the (x86_64-only) official logging DLL -
 * exactly what this file replaces. Declare the C++ entry point by hand
 * with the exact signature from Log.h so the mangled name matches. */
#include "aemu/base/logging/LogSeverity.h"

#include <cstdio>
#include <cstdlib>
#include <string>

LOGGING_API void __emu_log_print_str(LogSeverity prio, const char *file,
                                     int line, const std::string &msg);

namespace {

LogSeverity s_minLogLevel = EMULATOR_LOG_INFO;

const char *p0_severity_tag(LogSeverity sev)
{
    switch (sev) {
    case EMULATOR_LOG_VERBOSE:
        return "VERBOSE";
    case EMULATOR_LOG_DEBUG:
        return "DEBUG";
    case EMULATOR_LOG_INFO:
        return "INFO";
    case EMULATOR_LOG_WARNING:
        return "WARNING";
    case EMULATOR_LOG_ERROR:
        return "ERROR";
    case EMULATOR_LOG_FATAL:
        return "FATAL";
    default:
        return "UNKNOWN";
    }
}

} /* namespace */

LogSeverity getMinLogLevel(void)
{
    return s_minLogLevel;
}

void setMinLogLevel(LogSeverity level)
{
    s_minLogLevel = level;
}

void __emu_log_print_str(LogSeverity prio, const char *file, int line,
                         const std::string &msg)
{
    fprintf(stderr, "%s: %s:%d: %s\n", p0_severity_tag(prio),
            file ? file : "?", line, msg.c_str());
    fflush(stderr);
    if (prio >= EMULATOR_LOG_FATAL) {
        abort();
    }
}
