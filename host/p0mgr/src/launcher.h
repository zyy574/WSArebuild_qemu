#pragma once
// Native QEMU launcher + in-process fake HCI backend (C++).
// Replaces the PowerShell launch scripts and python fhci.py on the p0mgr
// runtime path.  Test-only helper scripts remain outside the product path.
#include <windows.h>
#include <string>

namespace p0 {

struct NativeLaunchResult {
    bool ok = false;
    DWORD pid = 0;
    std::wstring detail;
};

// Start QEMU directly (x64 or arm64 depending on the compiled target).
// The returned pid is the QEMU process; p0mgr owns adoption/stop via its
// normal qemu pid tracking.
NativeLaunchResult LaunchNativeQemu();

// Stop the background fake-HCI listener (call on process shutdown if desired).
void ShutdownNativeHelpers();

}  // namespace p0