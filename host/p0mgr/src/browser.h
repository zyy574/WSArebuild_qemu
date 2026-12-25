// Browser pass-through bridge (P0-浏览器内链直通):
// guest APK com.p0.hostbrowser dials 10.0.2.2:17006 (host loopback), one
// short-lived TCP connection per link, 4-byte LE length + UTF-8 JSON frame.
// Validation, manager setting gate, dedupe and ShellExecuteW live here;
// completely independent from the Engine worker / serial / Agent / AmHelper.
#pragma once
#include <string>

namespace p0 {

void StartBrowserBridge();
void StopBrowserBridge();

// Manager setting (settings.json browserPassThrough, env P0MGR_BROWSER overrides).
void SetBrowserPassThrough(bool on);
bool BrowserPassThrough();
void SetBrowserDebugLog(bool on);
bool BrowserDebugLog();

// "" when valid; otherwise a protocol error code (too_long / bad_url / bad_scheme).
std::string BrowserValidateUrl(const std::string& url);

}  // namespace p0