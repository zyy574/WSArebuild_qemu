package com.p0.hostime;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.drawable.BitmapDrawable;
import android.graphics.drawable.Drawable;
import android.util.Base64;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * P0 catalog service (frozen protocol, TK-S4-B): the host manager (p0mgr)
 * pulls the launchable-app list from the guest over TCP 17003.
 *
 * Transport: TCP, guest dials OUT to the host manager listener at
 * 10.0.2.2:17003 (assembly fix; see HOST_IP). Frame = 4-byte
 * little-endian length (payload only) + UTF-8 payload, identical to the
 * 17001 HostIME channel. Per connection any number of round trips:
 *   request "LIST" -> {"apps":[{"pkg","label","component","icon"}],"count":n}
 *   request "PING" -> "PONG"
 *   anything else  -> {"error":"unknown request"}
 *
 * Catalog source: PackageManager.queryIntentActivities(MAIN+LAUNCHER), one
 * entry per package (first launcher activity wins). "icon" is a 256x256 PNG
 * (aspect kept, centered, never stretched), base64 without newlines; an
 * entry whose icon cannot be rendered gets "" instead of breaking the list.
 * Excluded: the package owning the resolved HOME activity (resolved at
 * runtime, never hard-coded), our own package, and com.android.systemui.
 *
 * Failure isolation: this runs on its own daemon thread; bind failures are
 * logged and retried every 5s, and any Throwable inside the loop is caught
 * so the IME process (17001 channel) is never taken down by the catalog.
 */
public class P0CatalogServer {
    private static final String TAG = "P0Catalog";
    private static final int PORT = 17003;
    /* Assembly fix: guest-initiated link -- the agent dials OUT to the
     * host manager listener (10.0.2.2 from inside the guest), the same
     * proven direction as the 17001 HostIME channel. Host->guest via
     * slirp hostfwd proved unreliable for repeated connections. */
    private static final String HOST_IP = "10.0.2.2";
    private static final int MAX_FRAME = 8 * 1024 * 1024;
    private static final int ICON_PX = 256;
    private static final int CLIENT_READ_TIMEOUT_MS = 60000;
    private static final int RETRY_MS = 5000;
    private static final String SELF_PKG = "com.p0.hostime";
    private static final String SYSTEMUI_PKG = "com.android.systemui";

    private final Context mCtx;
    private volatile boolean mStop;
    private volatile Socket mConn;
    private Thread mThread;

    public P0CatalogServer(Context ctx) {
        mCtx = ctx.getApplicationContext();
    }

    /* Assembly fix (2026-12-14): the server is now started from both the
     * IME onCreate and the boot-time P0CatalogService (same process);
     * this process-wide guard makes start() idempotent across both. */
    private static final java.util.concurrent.atomic.AtomicBoolean sGlobalStarted =
            new java.util.concurrent.atomic.AtomicBoolean(false);

    public synchronized void start() {
        if (!sGlobalStarted.compareAndSet(false, true)) {
            Log.i(TAG, "catalog thread already running (global)");
            return;
        }
        if (mThread != null) {
            Log.i(TAG, "catalog thread already running");
            return;
        }
        mStop = false;
        mThread = new Thread(new Runnable() {
            @Override
            public void run() {
                connectLoop();
            }
        }, "p0catalog-accept");
        mThread.setDaemon(true);
        mThread.start();
        Log.i(TAG, "catalog thread started, port " + PORT);
    }

    public void stop() {
        mStop = true;
        Socket s = mConn;
        if (s != null) {
            try {
                s.close();
            } catch (IOException ignored) {
            }
        }
    }

    /* Outbound loop: dial the host manager and serve requests on that
     * one persistent connection until it drops, then redial. Replaces
     * the old listen/accept loop (assembly fix, see HOST_IP note). */
    private void connectLoop() {
        while (!mStop) {
            Socket s = null;
            try {
                s = new Socket();
                s.setTcpNoDelay(true);
                s.connect(new InetSocketAddress(HOST_IP, PORT), 5000);
                s.setSoTimeout(CLIENT_READ_TIMEOUT_MS);
                mConn = s;
                Log.i(TAG, "connected to host manager " + HOST_IP + ":" + PORT);
                serveClient(s);
            } catch (Throwable t) {
                if (!mStop) {
                    Log.w(TAG, "catalog link down: " + t + " (retry in " + RETRY_MS + "ms)");
                }
            } finally {
                if (s != null) {
                    try {
                        s.close();
                    } catch (IOException ignored) {
                    }
                }
                if (mConn == s) {
                    mConn = null;
                }
            }
            if (mStop) {
                break;
            }
            try {
                Thread.sleep(RETRY_MS);
            } catch (InterruptedException e) {
                break;
            }
        }
        Log.i(TAG, "catalog loop exit");
    }

    /** Sequential (one client at a time) round-trip loop for one connection. */
    private void serveClient(Socket c) throws IOException {
        InputStream in = c.getInputStream();
        OutputStream out = c.getOutputStream();
        byte[] lenBuf = new byte[4];
        while (!mStop) {
            readFully(in, lenBuf, 0, 4);
            int len = (lenBuf[0] & 0xFF)
                    | ((lenBuf[1] & 0xFF) << 8)
                    | ((lenBuf[2] & 0xFF) << 16)
                    | ((lenBuf[3] & 0xFF) << 24);
            if (len <= 0 || len > MAX_FRAME) {
                Log.w(TAG, "bad request frame length " + len);
                return;
            }
            byte[] body = new byte[len];
            readFully(in, body, 0, len);
            String req = new String(body, "UTF-8").trim();
            Log.i(TAG, "request: " + (req.length() > 32 ? req.substring(0, 32) + "..." : req));
            String resp;
            if ("PING".equals(req)) {
                resp = "PONG";
            } else if ("LIST".equals(req)) {
                resp = catalogJsonCached(false);
            } else if ("LIST_FORCE".equals(req)) {
                resp = catalogJsonCached(true);
            } else if ("INVALIDATE".equals(req)) {
                synchronized (mBuildLock) {
                    mCachedCatalogJson = null;
                    mCachedSignature = null;
                    mCachedAtMs = 0;
                }
                resp = "OK";
            } else {
                resp = "{\"error\":\"unknown request\"}";
            }
            sendFrame(out, resp);
        }
    }

    private static void sendFrame(OutputStream out, String text) throws IOException {
        byte[] b = text.getBytes("UTF-8");
        byte[] h = new byte[4];
        h[0] = (byte) (b.length & 0xFF);
        h[1] = (byte) ((b.length >> 8) & 0xFF);
        h[2] = (byte) ((b.length >> 16) & 0xFF);
        h[3] = (byte) ((b.length >> 24) & 0xFF);
        out.write(h);
        out.write(b);
        out.flush();
        Log.i(TAG, "response " + b.length + " bytes");
    }

    private static void readFully(InputStream in, byte[] buf, int off, int len) throws IOException {
        int got = 0;
        while (got < len) {
            int n = in.read(buf, off + got, len - got);
            if (n < 0) {
                throw new EOFException("client closed");
            }
            got += n;
        }
    }

    /* Catalog cache: package-signature checked on every LIST, with a per-pkg
     * row cache so an install/update only re-renders the new/changed app's
     * icon instead of all 256x256 PNG icons (which took ~24s on this guest).
     * LIST_FORCE bypasses the cache; INVALIDATE drops the assembled JSON but
     * keeps the per-pkg row cache. */
    private volatile String mCachedCatalogJson;
    private volatile long mCachedAtMs;
    private String mCachedSignature;
    private final Map<String, Row> mRowCache = new HashMap<String, Row>();
    private final Object mBuildLock = new Object();
    private static final long CATALOG_CACHE_TTL_MS = 120000;

    private static final class Candidate {
        final ActivityInfo ai;
        final String pkg;
        final String versionKey;

        Candidate(ActivityInfo ai, String pkg, String versionKey) {
            this.ai = ai;
            this.pkg = pkg;
            this.versionKey = versionKey;
        }
    }

    private List<Candidate> collectCandidates(PackageManager pm, String homePkg) {
        Intent launcher = new Intent(Intent.ACTION_MAIN);
        launcher.addCategory(Intent.CATEGORY_LAUNCHER);
        List<ResolveInfo> found = pm.queryIntentActivities(launcher, 0);
        List<Candidate> candidates = new ArrayList<Candidate>();
        Set<String> seen = new LinkedHashSet<String>();
        for (int i = 0; i < found.size(); i++) {
            ResolveInfo ri = found.get(i);
            ActivityInfo ai = ri.activityInfo;
            if (ai == null || ai.packageName == null) {
                continue;
            }
            String pkg = ai.packageName;
            if (SELF_PKG.equals(pkg) || SYSTEMUI_PKG.equals(pkg)) {
                continue;
            }
            if (homePkg != null && homePkg.equals(pkg)) {
                continue;
            }
            if (!seen.add(pkg)) {
                continue; // one entry per package: first launcher activity wins
            }
            long vc = 0;
            long updated = 0;
            try {
                PackageInfo pi = pm.getPackageInfo(pkg, 0);
                vc = pi.getLongVersionCode();
                updated = pi.lastUpdateTime;
            } catch (Throwable ignored) {
            }
            candidates.add(new Candidate(ai, pkg, vc + ":" + updated + ":" + ai.name));
        }
        Collections.sort(candidates, new Comparator<Candidate>() {
            @Override
            public int compare(Candidate a, Candidate b) {
                return a.pkg.compareTo(b.pkg);
            }
        });
        return candidates;
    }

    private static String signatureOf(List<Candidate> candidates) {
        StringBuilder sig = new StringBuilder(candidates.size() * 48);
        for (int i = 0; i < candidates.size(); i++) {
            Candidate c = candidates.get(i);
            sig.append(c.pkg).append('|').append(c.versionKey).append('\n');
        }
        return sig.toString();
    }

    private String catalogJsonCached(boolean force) {
        synchronized (mBuildLock) {
            PackageManager pm = mCtx.getPackageManager();
            String homePkg = resolveHomePackage(pm);
            List<Candidate> candidates = collectCandidates(pm, homePkg);
            String sig = signatureOf(candidates);
            long now = android.os.SystemClock.uptimeMillis();
            String cached = mCachedCatalogJson;
            if (!force && cached != null && sig.equals(mCachedSignature)
                    && now - mCachedAtMs < CATALOG_CACHE_TTL_MS) {
                return cached;
            }
            String built = buildCatalogJson(pm, candidates);
            mCachedCatalogJson = built;
            mCachedSignature = sig;
            mCachedAtMs = android.os.SystemClock.uptimeMillis();
            return built;
        }
    }

    private String buildCatalogJson(PackageManager pm, List<Candidate> candidates) {
        long t0 = android.os.SystemClock.uptimeMillis();
        Map<String, Row> oldCache = new HashMap<String, Row>(mRowCache);
        Map<String, Row> newCache = new HashMap<String, Row>();
        List<Row> rows = new ArrayList<Row>(candidates.size());
        int rendered = 0;
        int reused = 0;
        for (int i = 0; i < candidates.size(); i++) {
            Candidate c = candidates.get(i);
            ActivityInfo ai = c.ai;
            String pkg = c.pkg;
            String label = null;
            try {
                CharSequence cs = ai.loadLabel(pm);
                if (cs != null) {
                    label = cs.toString().trim();
                }
            } catch (Throwable t) {
                Log.w(TAG, "label failed for " + pkg + ": " + t);
            }
            if (label == null || label.length() == 0) {
                try {
                    CharSequence cs = ai.applicationInfo != null
                            ? ai.applicationInfo.loadLabel(pm) : null;
                    if (cs != null) {
                        label = cs.toString().trim();
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "app label failed for " + pkg + ": " + t);
                }
            }
            if (label == null || label.length() == 0) {
                label = pkg;
            }
            // ComponentName normalises relative activity names to the full
            // class name, so the host always gets "pkg/full.Class".
            ComponentName cn = new ComponentName(pkg, ai.name);
            String component = cn.flattenToString();
            Row old = oldCache.get(pkg);
            String icon;
            if (old != null && c.versionKey.equals(old.versionKey)
                    && component.equals(old.component) && label.equals(old.label)
                    && old.icon != null && old.icon.length() > 0) {
                icon = old.icon;
                reused++;
            } else {
                try {
                    icon = iconBase64(ai, pm);
                } catch (Throwable t) {
                    Log.w(TAG, "icon failed for " + pkg + ": " + t);
                    icon = "";
                }
                rendered++;
            }
            Row row = new Row(pkg, label, component, c.versionKey, icon);
            newCache.put(pkg, row);
            rows.add(row);
        }
        mRowCache.clear();
        mRowCache.putAll(newCache);
        Collections.sort(rows, new Comparator<Row>() {
            @Override
            public int compare(Row a, Row b) {
                int c = String.CASE_INSENSITIVE_ORDER.compare(a.label, b.label);
                return c != 0 ? c : a.pkg.compareTo(b.pkg);
            }
        });

        StringBuilder sb = new StringBuilder(64 * 1024);
        sb.append("{\"apps\":[");
        for (int i = 0; i < rows.size(); i++) {
            Row r = rows.get(i);
            if (i > 0) {
                sb.append(',');
            }
            sb.append("{\"pkg\":\"").append(jsonEscape(r.pkg)).append('"')
              .append(",\"label\":\"").append(jsonEscape(r.label)).append('"')
              .append(",\"component\":\"").append(jsonEscape(r.component)).append('"')
              .append(",\"icon\":\"").append(r.icon).append("\"}");
        }
        sb.append("],\"count\":").append(rows.size()).append('}');
        Log.i(TAG, "LIST: " + rows.size() + " apps in "
                + (android.os.SystemClock.uptimeMillis() - t0) + "ms (rendered="
                + rendered + " reused=" + reused + ")");
        return sb.toString();
    }

    /** Runtime resolution of the launcher/home owner (never hard-coded). */
    private String resolveHomePackage(PackageManager pm) {
        try {
            Intent home = new Intent(Intent.ACTION_MAIN);
            home.addCategory(Intent.CATEGORY_HOME);
            ResolveInfo ri = pm.resolveActivity(home, PackageManager.MATCH_DEFAULT_ONLY);
            if (ri != null && ri.activityInfo != null) {
                return ri.activityInfo.packageName;
            }
        } catch (Throwable t) {
            Log.w(TAG, "home resolve failed: " + t);
        }
        return null;
    }

    /** 256x256 PNG (aspect kept, centered for legacy bitmaps; vector /
     * adaptive icons rendered directly at 256 so they stay sharp in the
     * host mask), base64, or "" when unrenderable. */
    private String iconBase64(ActivityInfo ai, PackageManager pm) {
        Drawable d = ai.loadIcon(pm);
        if (d == null) {
            return "";
        }
        Bitmap out = Bitmap.createBitmap(ICON_PX, ICON_PX, Bitmap.Config.ARGB_8888);
        Canvas cv = new Canvas(out);
        if (d instanceof BitmapDrawable && ((BitmapDrawable) d).getBitmap() != null) {
            Bitmap src = ((BitmapDrawable) d).getBitmap();
            if (src.getWidth() <= 0 || src.getHeight() <= 0) {
                return "";
            }
            // Aspect-preserving fit into 256x256, centered on transparent canvas.
            float scale = Math.min((float) ICON_PX / src.getWidth(),
                    (float) ICON_PX / src.getHeight());
            int w = Math.max(1, Math.round(src.getWidth() * scale));
            int h = Math.max(1, Math.round(src.getHeight() * scale));
            Bitmap scaled = Bitmap.createScaledBitmap(src, w, h, true);
            cv.drawBitmap(scaled, (ICON_PX - w) / 2f, (ICON_PX - h) / 2f, null);
        } else {
            // Render vectors / adaptive icons directly at the target
            // resolution instead of upscaling a small intrinsic bitmap.
            int w = d.getIntrinsicWidth();
            int h = d.getIntrinsicHeight();
            if (w <= 0 || h <= 0) {
                d.setBounds(0, 0, ICON_PX, ICON_PX);
            } else {
                float scale = Math.min((float) ICON_PX / w, (float) ICON_PX / h);
                int dw = Math.max(1, Math.round(w * scale));
                int dh = Math.max(1, Math.round(h * scale));
                int left = (ICON_PX - dw) / 2;
                int top = (ICON_PX - dh) / 2;
                d.setBounds(left, top, left + dw, top + dh);
            }
            d.draw(cv);
        }
        ByteArrayOutputStream baos = new ByteArrayOutputStream(32768);
        if (!out.compress(Bitmap.CompressFormat.PNG, 100, baos)) {
            return "";
        }
        return Base64.encodeToString(baos.toByteArray(), Base64.NO_WRAP);
    }

    private static String jsonEscape(String s) {
        StringBuilder sb = new StringBuilder(s.length() + 8);
        for (int i = 0; i < s.length(); i++) {
            char ch = s.charAt(i);
            switch (ch) {
                case '"': sb.append("\\\""); break;
                case '\\': sb.append("\\\\"); break;
                case '\n': sb.append("\\n"); break;
                case '\r': sb.append("\\r"); break;
                case '\t': sb.append("\\t"); break;
                default:
                    if (ch < 0x20) {
                        sb.append(String.format("\\u%04x", (int) ch));
                    } else {
                        sb.append(ch);
                    }
            }
        }
        return sb.toString();
    }

    private static final class Row {
        final String pkg;
        final String label;
        final String component;
        final String versionKey;
        final String icon;

        Row(String pkg, String label, String component, String versionKey, String icon) {
            this.pkg = pkg;
            this.label = label;
            this.component = component;
            this.versionKey = versionKey;
            this.icon = icon;
        }
    }
}
