package com.p0.hostbrowser;

import org.json.JSONObject;

import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.nio.channels.SelectionKey;
import java.nio.channels.Selector;
import java.nio.channels.SocketChannel;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.List;

/**
 * P0 browser pass-through client: one short TCP connection per link to the
 * host manager (slirp alias 10.0.2.2 -> host loopback).
 *
 * The host prefers 127.0.0.1:17006 but Windows port-exclusion ranges
 * (winnat/Hyper-V) can block that port on some machines, so the host tries a
 * spaced candidate list and the guest probes the same list in parallel
 * (must stay in sync with browser.cpp StartBrowserBridge).
 *
 * Frame = 4-byte LE length + UTF-8 JSON (same frame format as 17003/17004).
 */
final class BrowserBridgeClient {
    static final String HOST = "10.0.2.2";
    static final int PORT_BASE = 17006;
    static final int PORT_STEP = 10;
    static final int PORT_COUNT = 50;
    static final int CONNECT_TIMEOUT_MS = 1500;
    static final int READ_TIMEOUT_MS = 2500;
    static final int TOTAL_RESPONSE_BUDGET_MS = 4500;
    static final int MAX_FRAME = 16384;
    static final int MAX_URL_BYTES = 8192;

    static final class Result {
        boolean ok;
        String err = "";
        String detail = "";
    }

    private BrowserBridgeClient() {}

    static int[] candidatePorts() {
        int[] a = new int[PORT_COUNT];
        for (int i = 0; i < PORT_COUNT; i++) a[i] = PORT_BASE + i * PORT_STEP;
        return a;
    }

    /** Local pre-check mirroring the host validation. Returns "" when valid. */
    static String validateLocal(String url) {
        if (url == null || url.isEmpty()) return "bad_url";
        byte[] ub;
        try {
            ub = url.getBytes("UTF-8");
        } catch (Exception e) {
            return "bad_url";
        }
        if (ub.length > MAX_URL_BYTES) return "too_long";
        for (int i = 0; i < url.length(); i++) {
            char c = url.charAt(i);
            if (c < 0x20 || c == 0x7f) return "bad_url";
        }
        String low = url.toLowerCase(java.util.Locale.ROOT);
        String rest;
        if (low.startsWith("http://")) {
            rest = url.substring(7);
        } else if (low.startsWith("https://")) {
            rest = url.substring(8);
        } else {
            return "bad_scheme";
        }
        if (rest.isEmpty()) return "bad_url";
        char c0 = rest.charAt(0);
        if (c0 == '/' || c0 == '?' || c0 == '#' || c0 == ' ' || c0 == '\t') return "bad_url";
        return "";
    }

    static Result open(String url, String pkg, String cls) {
        Result r = new Result();
        String localErr = validateLocal(url);
        if (!localErr.isEmpty()) {
            r.err = localErr;
            return r;
        }
        List<Socket> cands = null;
        try {
            JSONObject o = new JSONObject();
            o.put("v", 1);
            o.put("op", "open");
            o.put("url", url);
            o.put("pkg", pkg == null ? "" : pkg);
            o.put("cls", cls == null ? "" : cls);
            byte[] body = o.toString().getBytes("UTF-8");
            if (body.length > MAX_FRAME) {
                r.err = "too_long";
                return r;
            }
            cands = connectAny();
            if (cands.isEmpty()) {
                r.err = "timeout";
                return r;
            }
            long deadline = System.currentTimeMillis() + TOTAL_RESPONSE_BUDGET_MS;
            boolean sawTimeout = false;
            boolean sawIo = false;
            for (Socket s : cands) {
                int rem = (int) (deadline - System.currentTimeMillis());
                if (rem < 200) {
                    sawTimeout = true;
                    break;
                }
                try {
                    s.setTcpNoDelay(true);
                    s.setSoTimeout(Math.min(READ_TIMEOUT_MS, rem));
                    OutputStream out = s.getOutputStream();
                    InputStream in = s.getInputStream();
                    writeFrame(out, body);
                    byte[] resp = readFrame(in);
                    JSONObject jo = new JSONObject(new String(resp, "UTF-8"));
                    if (!jo.has("ok")) {
                        sawIo = true;
                        continue;
                    }
                    r.ok = jo.optBoolean("ok", false);
                    r.err = jo.optString("err", r.ok ? "" : "unknown");
                    r.detail = jo.optString("detail", "");
                    return r;
                } catch (SocketTimeoutException te) {
                    sawTimeout = true;
                } catch (IOException ioe) {
                    sawIo = true;
                } catch (Throwable t) {
                    sawIo = true;
                } finally {
                    closeSocketQuietly(s);
                }
            }
            r.err = (sawTimeout || !sawIo) ? "timeout" : "io_error";
        } catch (Throwable t) {
            r.err = "timeout";
        } finally {
            if (cands != null) {
                for (Socket s : cands) closeSocketQuietly(s);
            }
        }
        return r;
    }

    /**
     * Opens non-blocking connections to all candidate ports in parallel and
     * returns the ones that connected within CONNECT_TIMEOUT_MS. Parallel
     * probing matters because slirp makes closed 10.0.2.2 ports time out
     * instead of failing fast; a sequential scan would blow the watchdog.
     */
    private static List<Socket> connectAny() throws IOException {
        List<SocketChannel> pending = new ArrayList<SocketChannel>();
        List<Socket> ready = new ArrayList<Socket>();
        Selector sel = Selector.open();
        long deadline = System.currentTimeMillis() + CONNECT_TIMEOUT_MS;
        try {
            for (int port : candidatePorts()) {
                SocketChannel ch = null;
                try {
                    ch = SocketChannel.open();
                    ch.configureBlocking(false);
                    if (ch.connect(new InetSocketAddress(HOST, port))) {
                        ch.configureBlocking(true);
                        ready.add(ch.socket());
                    } else {
                        ch.register(sel, SelectionKey.OP_CONNECT);
                        pending.add(ch);
                    }
                } catch (IOException e) {
                    if (ch != null) closeQuietly(ch);
                }
            }
            while (!pending.isEmpty()) {
                long rem = deadline - System.currentTimeMillis();
                if (rem <= 0) break;
                int n;
                try {
                    n = sel.select(rem);
                } catch (IOException e) {
                    break;
                }
                if (n <= 0) break;
                Iterator<SelectionKey> it = sel.selectedKeys().iterator();
                while (it.hasNext()) {
                    SelectionKey k = it.next();
                    it.remove();
                    if (!k.isValid()) continue;
                    SocketChannel ch = (SocketChannel) k.channel();
                    try {
                        if (ch.finishConnect()) {
                            k.cancel();
                            pending.remove(ch);
                            ch.configureBlocking(true);
                            ready.add(ch.socket());
                        }
                    } catch (IOException e) {
                        k.cancel();
                        pending.remove(ch);
                        closeQuietly(ch);
                    }
                }
            }
        } finally {
            for (SocketChannel ch : pending) closeQuietly(ch);
            try { sel.close(); } catch (IOException ignored) {}
        }
        return ready;
    }

    private static void writeFrame(OutputStream out, byte[] body) throws IOException {
        byte[] h = new byte[4];
        h[0] = (byte) (body.length & 0xFF);
        h[1] = (byte) ((body.length >> 8) & 0xFF);
        h[2] = (byte) ((body.length >> 16) & 0xFF);
        h[3] = (byte) ((body.length >> 24) & 0xFF);
        out.write(h);
        out.write(body);
        out.flush();
    }

    private static byte[] readFrame(InputStream in) throws IOException {
        byte[] h = new byte[4];
        readFully(in, h, 0, 4);
        int len = (h[0] & 0xFF) | ((h[1] & 0xFF) << 8) | ((h[2] & 0xFF) << 16) | ((h[3] & 0xFF) << 24);
        if (len <= 0 || len > MAX_FRAME) throw new IOException("bad frame len " + len);
        byte[] body = new byte[len];
        readFully(in, body, 0, len);
        return body;
    }

    private static void readFully(InputStream in, byte[] buf, int off, int len) throws IOException {
        int got = 0;
        while (got < len) {
            int n = in.read(buf, off + got, len - got);
            if (n < 0) throw new EOFException("closed");
            got += n;
        }
    }

    private static void closeQuietly(SocketChannel ch) {
        try { ch.close(); } catch (IOException ignored) {}
    }

    private static void closeSocketQuietly(Socket s) {
        try { s.close(); } catch (IOException ignored) {}
    }
}