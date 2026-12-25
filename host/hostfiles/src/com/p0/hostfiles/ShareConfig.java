package com.p0.hostfiles;

import android.util.Log;

import org.json.JSONObject;

import java.io.File;
import java.io.FileInputStream;

/**
 * Reads share.json written by p0mgr at attach:
 *   /data/data/com.p0.hostfiles/files/share.json  {"v":1,"port":17007,"token":"<32hex>"}
 * Falls back to /sdcard/Android/data/com.p0.hostfiles/files/share.json.
 * mtime checked at most once per 2s; never logs the full token.
 */
final class ShareConfig {
    static final String TAG = "P0Share";
    static final String[] PATHS = {
        "/data/data/com.p0.hostfiles/files/share.json",
        "/sdcard/Android/data/com.p0.hostfiles/files/share.json",
    };
    private static final long CHECK_MS = 2000;

    private static long lastCheck = 0;
    private static long cachedMtime = -1;
    private static String host = "10.0.2.2";
    private static int port = 17007;
    private static String token = "";
    private static String source = "";

    private ShareConfig() {}

    static synchronized void reloadIfNeeded() {
        long now = System.currentTimeMillis();
        if (now - lastCheck < CHECK_MS) return;
        lastCheck = now;
        for (String p : PATHS) {
            File f = new File(p);
            if (!f.exists() || !f.isFile()) continue;
            long mt = f.lastModified();
            if (p.equals(source) && mt == cachedMtime && !token.isEmpty()) return;
            try {
                FileInputStream in = new FileInputStream(f);
                byte[] buf = new byte[(int) Math.min(4096, f.length())];
                int n = in.read(buf);
                in.close();
                if (n <= 0) continue;
                JSONObject j = new JSONObject(new String(buf, 0, n, "UTF-8"));
                String tk = j.optString("token", "");
                if (tk.length() < 16) continue;
                token = tk;
                port = j.optInt("port", 17007);
                host = j.optString("host", "10.0.2.2");
                cachedMtime = mt;
                source = p;
                Log.i(TAG, "config reload port=" + port + " token=****");
                return;
            } catch (Exception e) {
                Log.w(TAG, "config parse fail " + p + " " + e);
            }
        }
        if (source.isEmpty() && token.isEmpty()) {
            Log.i(TAG, "config missing");
        }
    }

    static synchronized String token() {
        reloadIfNeeded();
        return token;
    }

    static synchronized int port() {
        reloadIfNeeded();
        return port;
    }

    static synchronized String host() {
        reloadIfNeeded();
        return host;
    }

    static synchronized boolean ready() {
        reloadIfNeeded();
        return !token.isEmpty();
    }
}