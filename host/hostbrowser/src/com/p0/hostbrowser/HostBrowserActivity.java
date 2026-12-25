package com.p0.hostbrowser;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.widget.Toast;

import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Headless http/https ACTION_VIEW receiver: forwards the URL to the Windows
 * host manager (com.p0.hostime is untouched) and finishes immediately.
 * No UI on success; Toast only on failures. Any failure path finishes the
 * activity so the calling app is never left blocked behind it.
 */
public class HostBrowserActivity extends Activity {
    private static final String TAG = "P0Browser";
    private static final long WATCHDOG_MS = 8000;

    private final AtomicBoolean mDone = new AtomicBoolean(false);
    private final Handler mMain = new Handler(Looper.getMainLooper());

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        try {
            handleIntent(getIntent());
        } catch (Throwable t) {
            Log.w(TAG, "handleIntent failed: " + t);
            finishWithToast("链接处理失败");
        }
    }

    private void handleIntent(Intent in) {
        if (in == null || !Intent.ACTION_VIEW.equals(in.getAction())) {
            Log.i(TAG, "ignore non-VIEW intent");
            finishOnce();
            return;
        }
        final String url = in.getDataString();
        if (url == null || url.isEmpty()) {
            Log.i(TAG, "reject reason=no_data");
            finishWithToast("链接无效，未打开");
            return;
        }
        String localErr = BrowserBridgeClient.validateLocal(url);
        if (!localErr.isEmpty()) {
            Log.i(TAG, "reject reason=" + localErr + " len=" + url.length());
            finishWithToast("too_long".equals(localErr) ? "链接过长，未打开" : "链接无效，未打开");
            return;
        }
        final String pkg = callerPackage(in);
        Log.i(TAG, "recv scheme=" + schemeOf(url) + " host=" + hostOf(url)
                + " len=" + url.length() + " caller=" + pkg);

        mMain.postDelayed(new Runnable() {
            @Override public void run() {
                if (mDone.compareAndSet(false, true)) {
                    Log.w(TAG, "forward fail err=watchdog");
                    toast("宿主管理器响应超时，链接未确认打开");
                    doFinish();
                }
            }
        }, WATCHDOG_MS);

        Thread t = new Thread(new Runnable() {
            @Override public void run() {
                final BrowserBridgeClient.Result r =
                        BrowserBridgeClient.open(url, pkg, getClass().getName());
                mMain.post(new Runnable() {
                    @Override public void run() {
                        if (!mDone.compareAndSet(false, true)) return;
                        onResult(url, r);
                    }
                });
            }
        }, "p0browser-net");
        t.setDaemon(true);
        t.start();
    }

    private void onResult(String url, BrowserBridgeClient.Result r) {
        if (r.ok) {
            Log.i(TAG, "forward ok=1");
            doFinish();
            return;
        }
        Log.i(TAG, "forward fail err=" + r.err + (r.detail.isEmpty() ? "" : " detail=" + r.detail));
        if ("disabled".equals(r.err)) {
            fallbackToAndroid(url);
            return;
        }
        String msg;
        if ("connect_refused".equals(r.err)) {
            msg = "未连接宿主管理器，无法在 Windows 打开链接";
        } else if ("timeout".equals(r.err)) {
            msg = "宿主管理器响应超时，链接未确认打开";
        } else if ("too_long".equals(r.err)) {
            msg = "链接过长，未打开";
        } else if ("bad_url".equals(r.err) || "bad_scheme".equals(r.err)) {
            msg = "链接无效，未打开";
        } else if ("no_browser".equals(r.err)) {
            msg = "Windows 未设置默认浏览器，无法打开链接";
        } else if ("open_failed".equals(r.err)) {
            msg = "Windows 打开浏览器失败（code=" + r.detail + "）";
        } else {
            msg = "无法在 Windows 打开链接（" + r.err + "）";
        }
        toast(msg);
        doFinish();
    }

    /** Pass-through disabled: hand off to another Android browser / chooser. */
    private void fallbackToAndroid(String url) {
        try {
            Intent web = new Intent(Intent.ACTION_VIEW, Uri.parse(url));
            web.addCategory(Intent.CATEGORY_BROWSABLE);
            PackageManager pm = getPackageManager();
            List<ResolveInfo> list = pm.queryIntentActivities(web, PackageManager.MATCH_DEFAULT_ONLY);
            int others = 0;
            if (list != null) {
                for (ResolveInfo ri : list) {
                    if (ri.activityInfo != null && !getPackageName().equals(ri.activityInfo.packageName))
                        others++;
                }
            }
            if (others == 0) {
                Log.i(TAG, "fallback none (no other Android browser)");
                toast("已关闭链接直通，且设备没有 Android 浏览器");
                doFinish();
                return;
            }
            Intent chooser = Intent.createChooser(web, null);
            chooser.putExtra(Intent.EXTRA_EXCLUDE_COMPONENTS,
                    new ComponentName[] { new ComponentName(this, HostBrowserActivity.class) });
            startActivity(chooser);
            Log.i(TAG, "fallback chooser others=" + others);
        } catch (Throwable t) {
            Log.w(TAG, "fallback failed: " + t);
            toast("已关闭链接直通，未找到可用的 Android 浏览器");
        }
        doFinish();
    }

    private String callerPackage(Intent in) {
        try {
            if (Build.VERSION.SDK_INT >= 34) {
                String lp = getLaunchedFromPackage();
                if (lp != null && !lp.isEmpty()) return lp;
            }
        } catch (Throwable ignored) {}
        try {
            Uri ref = getReferrer();
            if (ref != null && ref.getHost() != null) return ref.getHost();
        } catch (Throwable ignored) {}
        return "";
    }

    private static String schemeOf(String url) {
        int p = url.indexOf("://");
        return p > 0 ? url.substring(0, p).toLowerCase(java.util.Locale.ROOT) : "?";
    }

    private static String hostOf(String url) {
        int p = url.indexOf("://");
        if (p < 0) return "?";
        String rest = url.substring(p + 3);
        int e = rest.length();
        for (int i = 0; i < rest.length(); i++) {
            char c = rest.charAt(i);
            if (c == '/' || c == '?' || c == '#' || c == ' ' || c == '\t') { e = i; break; }
        }
        String h = rest.substring(0, e);
        if (h.length() > 120) h = h.substring(0, 120);
        return h;
    }

    private void toast(final String msg) {
        try {
            Toast.makeText(getApplicationContext(), msg, Toast.LENGTH_SHORT).show();
        } catch (Throwable ignored) {}
    }

    private void finishWithToast(String msg) {
        if (!mDone.compareAndSet(false, true)) return;
        toast(msg);
        doFinish();
    }

    private void finishOnce() {
        if (!mDone.compareAndSet(false, true)) return;
        doFinish();
    }

    private void doFinish() {
        try { finish(); } catch (Throwable ignored) {}
        try { overridePendingTransition(0, 0); } catch (Throwable ignored) {}
    }
}