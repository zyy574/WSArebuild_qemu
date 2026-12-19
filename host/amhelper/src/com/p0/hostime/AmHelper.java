package com.p0.hostime;

import android.content.ComponentName;
import android.content.Intent;
import android.os.Bundle;
import android.os.SystemClock;

import java.io.BufferedReader;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.List;

/**
 * P0AM1: persistent shell-uid helper run via app_process (uid 2000).
 * Dials OUT to the host manager listener at 10.0.2.2:17004 (same proven
 * direction as the catalog agent). Frame = 4-byte LE length + UTF-8.
 * Requests (space separated):
 *   PING                          -> PONG P0AM1 v1 uid=<uid>
 *   START <component> <display>   -> OK START result=<n> ms=<cost> via=<sig>
 *   STARTEXEC <component> <disp>  -> exec "am start" (timing comparison)
 *   TOPS                          -> OK TOPS [<disp>=<pkg> ...] ms=<cost>
 *   FORCESTOP <pkg>               -> OK FORCESTOP ms=<cost> via=<...>
 *   DUMPAM                        -> OK DUMPAM <signatures joined by '|'>
 * Anything else -> ERR <msg>. All START/TOPS work that used to go over the
 * 38400 serial console now runs in-process: no app_process spawn per call,
 * no shell wrapper, no marker polling.
 */
public class AmHelper {
    private static final String TAG = "P0AM1";
    private static final String HOST_IP = "10.0.2.2";
    private static final int DEFAULT_PORT = 17004;
    private static final int MAX_FRAME = 1024 * 1024;
    private static final String VERSION = "v4";

    private static Object sAm;            // IActivityManager proxy
    private static Class<?> sAmClass;     // android.app.IActivityManager

    public static void main(String[] args) {
        int port = DEFAULT_PORT;
        if (args.length > 0) {
            try { port = Integer.parseInt(args[0]); } catch (Exception ignored) {}
        }
        log("start port=" + port + " uid=" + android.os.Process.myUid()
                + " pid=" + android.os.Process.myPid());
        while (true) {
            Socket s = null;
            try {
                s = new Socket();
                s.setTcpNoDelay(true);
                s.connect(new InetSocketAddress(HOST_IP, port), 5000);
                s.setSoTimeout(300000);
                log("connected to manager " + HOST_IP + ":" + port);
                serve(s);
            } catch (Throwable t) {
                log("link down: " + t + " (retry in 3s)");
            } finally {
                if (s != null) {
                    try { s.close(); } catch (IOException ignored) {}
                }
            }
            try { Thread.sleep(3000); } catch (InterruptedException e) { return; }
        }
    }

    private static void serve(Socket c) throws IOException {
        InputStream in = c.getInputStream();
        OutputStream out = c.getOutputStream();
        byte[] lenBuf = new byte[4];
        while (true) {
            try {
                readFully(in, lenBuf, 0, 4);
            } catch (SocketTimeoutException idle) {
                continue; // manager may idle between launches; keep conn
            }
            int len = (lenBuf[0] & 0xFF) | ((lenBuf[1] & 0xFF) << 8)
                    | ((lenBuf[2] & 0xFF) << 16) | ((lenBuf[3] & 0xFF) << 24);
            if (len <= 0 || len > MAX_FRAME) throw new IOException("bad frame len " + len);
            byte[] body = new byte[len];
            readFully(in, body, 0, len);
            String req = new String(body, "UTF-8").trim();
            String resp;
            try {
                resp = handle(req);
            } catch (Throwable t) {
                resp = "ERR " + sanitize(String.valueOf(t));
                log("handle failed req=" + req + " : " + t);
            }
            sendFrame(out, resp);
        }
    }

    private static String handle(String req) throws Exception {
        if ("PING".equals(req)) {
            return "PONG P0AM1 " + VERSION + " uid=" + android.os.Process.myUid()
                    + " pid=" + android.os.Process.myPid();
        }
        if (req.startsWith("DUMPAM")) {
            return "OK DUMPAM " + sanitize(dumpAmSignatures());
        }
        if (req.startsWith("STARTEXEC ")) {
            String[] p = req.split(" ");
            return startExec(p[1], Integer.parseInt(p[2]));
        }
        if (req.startsWith("START ")) {
            String[] p = req.split(" ");
            return start(p[1], Integer.parseInt(p[2]));
        }
        if (req.startsWith("TOPS")) {
            return tops();
        }
        if (req.startsWith("FORCESTOP ")) {
            String[] p = req.split(" ");
            return forceStop(p[1]);
        }
        if (req.startsWith("DUMPATM")) {
            return "OK DUMPATM " + sanitize(dumpAtmSignatures());
        }
        if (req.startsWith("TASKS")) {
            return tasks();
        }
        if (req.startsWith("MOVETASK ")) {
            String[] p = req.split(" ");
            return moveTask(p[1], Integer.parseInt(p[2]));
        }
        return "ERR unknown request";
    }

    // ---------------- START via reflective binder ----------------

    private static String start(String component, int display) throws Exception {
        long t0 = SystemClock.uptimeMillis();
        ComponentName cn = ComponentName.unflattenFromString(component);
        if (cn == null) return "ERR START bad component " + component;
        Intent intent = new Intent();
        intent.setComponent(cn);
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);

        Bundle opts = null;
        try {
            Class<?> aoClass = Class.forName("android.app.ActivityOptions");
            Method makeBasic = aoClass.getMethod("makeBasic");
            Object ao = makeBasic.invoke(null);
            aoClass.getMethod("setLaunchDisplayId", int.class).invoke(ao, display);
            opts = (Bundle) aoClass.getMethod("toBundle").invoke(ao);
        } catch (Throwable t) {
            log("ActivityOptions reflection failed: " + t);
        }

        Object am = activityManager();
        Method best = null;
        for (Method m : amInterface().getMethods()) {
            if (!"startActivityAsUser".equals(m.getName())) continue;
            if (best == null || m.getParameterCount() > best.getParameterCount()) best = m;
        }
        if (best == null) return "ERR START no startActivityAsUser on IActivityManager";

        Class<?>[] pts = best.getParameterTypes();
        /* API36 signature (DUMPAM): startActivityAsUser(IApplicationThread,
         * String, Intent, String, IBinder, String, int, int, ProfilerInfo,
         * Bundle, int) -- the trailing int is userId, NOT displayId; the
         * display comes from ActivityOptions.setLaunchDisplayId in the
         * Bundle. Filling the last int with the display id made AMS resolve
         * the component in a nonexistent user -> START_CLASS_NOT_FOUND (-92).
         * ints: [requestCode=0, flags=intent flags, userId=0]. */
        int intCount = 0;
        for (int i = 0; i < pts.length; i++) if (pts[i] == int.class) intCount++;
        Object[] argv = new Object[pts.length];
        int strIdx = 0;
        int intIdx = 0;
        for (int i = 0; i < pts.length; i++) {
            Class<?> pt = pts[i];
            if (pt == Intent.class) argv[i] = intent;
            else if (pt == Bundle.class) argv[i] = opts;
            else if (pt == String.class) argv[i] = (strIdx++ == 0) ? "android" : null;
            else if (pt == int.class) {
                argv[i] = (intCount >= 3 && intIdx == 1) ? intent.getFlags() : 0;
                intIdx++;
            }
            else if (pt == long.class) argv[i] = 0L;
            else if (pt == boolean.class) argv[i] = Boolean.FALSE;
            else if (pt == float.class) argv[i] = 0f;
            else argv[i] = null; // IBinder / IApplicationThread / ProfilerInfo / arrays
        }
        Object res;
        try {
            res = best.invoke(am, argv);
        } catch (InvocationTargetException e) {
            return "ERR START invoke failed: " + sanitize(String.valueOf(e.getCause()))
                    + " sig=" + sanitize(sig(best));
        }
        long ms = SystemClock.uptimeMillis() - t0;
        log("START " + component + " disp=" + display + " result=" + res + " ms=" + ms);
        return "OK START result=" + res + " ms=" + ms + " via=" + sanitize(sig(best));
    }

    private static String startExec(String component, int display) throws Exception {
        long t0 = SystemClock.uptimeMillis();
        Process p = new ProcessBuilder("/system/bin/am", "start", "-n", component,
                "--display", String.valueOf(display)).redirectErrorStream(true).start();
        drain(p.getInputStream());
        int rc = p.waitFor();
        long ms = SystemClock.uptimeMillis() - t0;
        return "OK STARTEXEC rc=" + rc + " ms=" + ms;
    }

    // ---------------- TOPS via in-helper native dumpsys ----------------

    private static String tops() throws Exception {
        long t0 = SystemClock.uptimeMillis();
        Process p = new ProcessBuilder("/system/bin/dumpsys", "activity", "activities")
                .redirectErrorStream(true).start();
        BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream(), "UTF-8"));
        StringBuilder sb = new StringBuilder("OK TOPS");
        int cur = -1;
        boolean rotPending = false;
        int rotFallback = -1;
        String line;
        while ((line = r.readLine()) != null) {
            int dp = line.indexOf("Display #");
            if (dp >= 0) {
                if (rotPending && cur >= 0 && rotFallback >= 0)
                    sb.append(" rot").append(cur).append('=').append(rotFallback);
                int i = dp + 9, val = 0;
                boolean any = false;
                while (i < line.length() && Character.isDigit(line.charAt(i))) {
                    val = val * 10 + (line.charAt(i) - '0');
                    i++; any = true;
                }
                if (any) { cur = val; rotPending = false; rotFallback = -1; }
            }
            /* Only per-display "topResumedActivity=ActivityRecord{" belongs to
             * the current Display #N section.  Android 16 also prints a
             * trailing global summary line "ResumedActivity: ActivityRecord{"
             * after the last display section; treating that as a display top
             * falsely assigns the focused app to Display #4 (duplicate top on
             * two displays -> manager reconcile rebinds forever). */
            int tp = line.indexOf("topResumedActivity=ActivityRecord{");
            String marker = "topResumedActivity=ActivityRecord{";
            if (tp >= 0 && cur >= 0) {
                if (rotPending && rotFallback >= 0)
                    sb.append(" rot").append(cur).append('=').append(rotFallback);
                String rest = line.substring(tp + marker.length());
                for (String tok : rest.split("[ }]+")) {
                    int sl = tok.indexOf('/');
                    if (sl > 0 && tok.substring(0, sl).indexOf('.') >= 0) {
                        sb.append(' ').append(cur).append('=').append(tok, 0, sl);
                        break;
                    }
                }
                /* Display rotation appears in the ActivityRecord's config
                 * block that follows.  mGlobalConfig is the app's own
                 * (possibly letterboxed) config and can report ROTATION_0
                 * even when the display is rotated; the display override is
                 * in mOverrideConfig.  Prefer mOverrideConfig, fall back to
                 * mGlobalConfig only if no override line shows up. */
                rotPending = true;
                rotFallback = -1;
            }
            if (rotPending && cur >= 0) {
                int rp = line.indexOf("mDisplayRotation=ROTATION_");
                if (rp >= 0) {
                    int i = rp + "mDisplayRotation=ROTATION_".length(), deg = 0;
                    boolean any = false;
                    while (i < line.length() && Character.isDigit(line.charAt(i))) {
                        deg = deg * 10 + (line.charAt(i) - '0');
                        i++; any = true;
                    }
                    if (any) {
                        if (line.indexOf("mOverrideConfig=") >= 0) {
                            sb.append(" rot").append(cur).append('=').append(deg);
                            rotPending = false;
                            rotFallback = -1;
                        } else if (rotFallback < 0 && line.indexOf("mGlobalConfig=") >= 0) {
                            rotFallback = deg;
                        }
                    }
                }
            }
        }
        if (rotPending && cur >= 0 && rotFallback >= 0)
            sb.append(" rot").append(cur).append('=').append(rotFallback);
        p.waitFor();
        long ms = SystemClock.uptimeMillis() - t0;
        sb.append(" ms=").append(ms);
        return sb.toString();
    }

    // ---------------- FORCESTOP ----------------

    private static String forceStop(String pkg) throws Exception {
        long t0 = SystemClock.uptimeMillis();
        try {
            Object am = activityManager();
            Method best = null;
            for (Method m : amInterface().getMethods()) {
                if (!"forceStopPackage".equals(m.getName())) continue;
                if (best == null || m.getParameterCount() < best.getParameterCount()) best = m;
            }
            if (best != null) {
                Class<?>[] pts = best.getParameterTypes();
                Object[] argv = new Object[pts.length];
                int strIdx = 0;
                for (int i = 0; i < pts.length; i++) {
                    Class<?> pt = pts[i];
                    if (pt == String.class) argv[i] = (strIdx++ == 0) ? pkg : null;
                    else if (pt == int.class) argv[i] = 0;
                    else if (pt == boolean.class) argv[i] = Boolean.FALSE;
                    else argv[i] = null;
                }
                best.invoke(am, argv);
                long ms = SystemClock.uptimeMillis() - t0;
                return "OK FORCESTOP ms=" + ms + " via=binder";
            }
        } catch (Throwable t) {
            log("forceStop binder failed, exec fallback: " + t);
        }
        Process p = new ProcessBuilder("/system/bin/am", "force-stop", pkg)
                .redirectErrorStream(true).start();
        drain(p.getInputStream());
        p.waitFor();
        return "OK FORCESTOP ms=" + (SystemClock.uptimeMillis() - t0) + " via=exec";
    }

    // ---------------- TASKS / MOVETASK (§45) ----------------

    private static Object fieldValue(Object obj, String name) {
        Class<?> c = obj.getClass();
        while (c != null) {
            try {
                java.lang.reflect.Field f = c.getField(name);
                return f.get(obj);
            } catch (NoSuchFieldException e) {
                try {
                    java.lang.reflect.Field f = c.getDeclaredField(name);
                    f.setAccessible(true);
                    return f.get(obj);
                } catch (Exception ignored) { }
                c = c.getSuperclass();
            } catch (Exception e) {
                return null;
            }
        }
        return null;
    }

    private static String tasks() throws Exception {
        Object am = activityManager();
        Method m = amInterface().getMethod("getTasks", int.class);
        List<?> list = (List<?>) m.invoke(am, 30);
        StringBuilder sb = new StringBuilder("OK TASKS");
        if (list != null) {
            for (Object t : list) {
                Object top = fieldValue(t, "topActivity");
                Object base = fieldValue(t, "baseActivity");
                Object tid = fieldValue(t, "taskId");
                Object disp = fieldValue(t, "displayId");
                ComponentName cn = (top instanceof ComponentName) ? (ComponentName) top
                        : (base instanceof ComponentName) ? (ComponentName) base : null;
                sb.append(' ').append(tid).append(':')
                  .append(cn != null ? cn.getPackageName() : "?")
                  .append('@').append(disp);
            }
        }
        return sb.toString();
    }

    private static int findTaskId(String pkg) throws Exception {
        Object am = activityManager();
        Method m = amInterface().getMethod("getTasks", int.class);
        List<?> list = (List<?>) m.invoke(am, 30);
        if (list == null) return -1;
        for (Object t : list) {
            Object top = fieldValue(t, "topActivity");
            Object base = fieldValue(t, "baseActivity");
            ComponentName cn = (top instanceof ComponentName) ? (ComponentName) top
                    : (base instanceof ComponentName) ? (ComponentName) base : null;
            if (cn != null && pkg.equals(cn.getPackageName())) {
                Object tid = fieldValue(t, "taskId");
                return (tid instanceof Number) ? ((Number) tid).intValue() : -1;
            }
        }
        return -1;
    }

    private static String moveTask(String pkg, int display) throws Exception {
        long t0 = SystemClock.uptimeMillis();
        int tid = findTaskId(pkg);
        if (tid < 0) return "ERR MOVETASK task not found for " + pkg;
        // IActivityManager.moveTaskToDisplay(int,int) on older releases.
        Object am = activityManager();
        try {
            Method m = amInterface().getMethod("moveTaskToDisplay", int.class, int.class);
            m.invoke(am, tid, display);
            return "OK MOVETASK tid=" + tid + " to=" + display + " ms="
                    + (SystemClock.uptimeMillis() - t0) + " via=IAM";
        } catch (NoSuchMethodException ignored) {
        }
        // API36: IActivityTaskManager.aidl (android16-release) only declares
        // moveRootTaskToDisplay(int taskId, int displayId) -- there is no
        // moveTaskToDisplay, which is why the old reflection failed with
        // NoSuchMethodException. Try the current name first, legacy second.
        Class<?> atmClass = Class.forName("android.app.IActivityTaskManager");
        Class<?> sm = Class.forName("android.os.ServiceManager");
        Object binder = sm.getMethod("getService", String.class).invoke(null, "activity_task");
        Class<?> atmStub = Class.forName("android.app.IActivityTaskManager$Stub");
        Object atm = atmStub.getMethod("asInterface", Class.forName("android.os.IBinder"))
                .invoke(null, binder);
        for (String name : new String[] { "moveRootTaskToDisplay", "moveTaskToDisplay" }) {
            try {
                Method m = atmClass.getMethod(name, int.class, int.class);
                m.invoke(atm, tid, display);
                return "OK MOVETASK tid=" + tid + " to=" + display + " ms="
                        + (SystemClock.uptimeMillis() - t0) + " via=IATM." + name;
            } catch (NoSuchMethodException ignored) {
            }
        }
        return "ERR MOVETASK no moveTask method on IActivityTaskManager (expected moveRootTaskToDisplay)";
    }

    private static String dumpAtmSignatures() {
        StringBuilder sb = new StringBuilder();
        try {
            Class<?> atmClass = Class.forName("android.app.IActivityTaskManager");
            for (Method m : atmClass.getMethods()) {
                String n = m.getName();
                if (n.contains("move") || n.contains("Task")) {
                    if (sb.length() > 0) sb.append('|');
                    sb.append(sig(m));
                }
            }
        } catch (Throwable t) {
            sb.append("IATM dump failed: ").append(t);
        }
        try {
            for (Method m : amInterface().getMethods()) {
                String n = m.getName();
                if (n.contains("move")) {
                    if (sb.length() > 0) sb.append('|');
                    sb.append("IAM:").append(sig(m));
                }
            }
        } catch (Throwable t) {
            sb.append("|IAM dump failed: ").append(t);
        }
        // RunningTaskInfo fields (for displayId availability)
        try {
            Class<?> rti = Class.forName("android.app.ActivityManager$RunningTaskInfo");
            sb.append("|RTIfields:");
            boolean first = true;
            for (java.lang.reflect.Field f : rti.getFields()) {
                if (!first) sb.append(',');
                first = false;
                sb.append(f.getName());
            }
        } catch (Throwable t) {
            sb.append("|RTI fields failed: ").append(t);
        }
        return sb.toString();
    }

    // ---------------- binder plumbing ----------------

    private static Class<?> amInterface() throws Exception {
        if (sAmClass == null) sAmClass = Class.forName("android.app.IActivityManager");
        return sAmClass;
    }

    private static Object activityManager() throws Exception {
        if (sAm != null) return sAm;
        Throwable last = null;
        // Path 1: ActivityManager.getService() (what the am command uses)
        try {
            Class<?> amClass = Class.forName("android.app.ActivityManager");
            Method m = amClass.getMethod("getService");
            sAm = m.invoke(null);
            if (sAm != null) return sAm;
        } catch (Throwable t) { last = t; }
        // Path 2: ServiceManager + Stub.asInterface
        try {
            Class<?> sm = Class.forName("android.os.ServiceManager");
            Object binder = sm.getMethod("getService", String.class).invoke(null, "activity");
            Class<?> stub = Class.forName("android.app.IActivityManager$Stub");
            sAm = stub.getMethod("asInterface", Class.forName("android.os.IBinder"))
                    .invoke(null, binder);
            if (sAm != null) return sAm;
        } catch (Throwable t) { last = t; }
        throw new IllegalStateException("no IActivityManager: " + last);
    }

    private static String dumpAmSignatures() {
        try {
            StringBuilder sb = new StringBuilder();
            for (Method m : amInterface().getMethods()) {
                String n = m.getName();
                if (n.contains("startActivity") || n.contains("forceStop")
                        || n.contains("getTasks")) {
                    if (sb.length() > 0) sb.append('|');
                    sb.append(sig(m));
                }
            }
            return sb.toString();
        } catch (Throwable t) {
            return "dump failed: " + t;
        }
    }

    private static String sig(Method m) {
        StringBuilder sb = new StringBuilder(m.getName()).append('(');
        Class<?>[] pts = m.getParameterTypes();
        for (int i = 0; i < pts.length; i++) {
            if (i > 0) sb.append(',');
            sb.append(pts[i].getSimpleName());
        }
        return sb.append(')').toString();
    }

    // ---------------- io helpers ----------------

    private static void drain(InputStream in) throws IOException {
        BufferedReader r = new BufferedReader(new InputStreamReader(in, "UTF-8"));
        while (r.readLine() != null) { /* discard */ }
    }

    private static void readFully(InputStream in, byte[] buf, int off, int len) throws IOException {
        int got = 0;
        while (got < len) {
            int n = in.read(buf, off + got, len - got);
            if (n < 0) throw new EOFException("closed");
            got += n;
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
    }

    private static String sanitize(String s) {
        return s.replace('\n', '|').replace('\r', '|');
    }

    private static void log(String msg) {
        System.out.println(TAG + " " + SystemClock.uptimeMillis() + " " + msg);
        System.out.flush();
        try { android.util.Log.i(TAG, msg); } catch (Throwable ignored) {}
    }
}
