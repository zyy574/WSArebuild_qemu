package com.p0.hostbrowser;

import org.json.JSONObject;

import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.ConnectException;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.SocketTimeoutException;

/**
 * P0 browser pass-through client: one short TCP connection per link to the
 * host manager (slirp alias 10.0.2.2 -> host loopback 127.0.0.1:17006).
 * Frame = 4-byte LE length + UTF-8 JSON (same frame format as 17003/17004).
 */
final class BrowserBridgeClient {
    static final String HOST = "10.0.2.2";
    static final int PORT = 17006;
    static final int CONNECT_TIMEOUT_MS = 1500;
    static final int READ_TIMEOUT_MS = 5000;
    static final int MAX_FRAME = 16384;
    static final int MAX_URL_BYTES = 8192;

    static final class Result {
        boolean ok;
        String err = "";
        String detail = "";
    }

    private BrowserBridgeClient() {}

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
        Socket s = null;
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
            s = new Socket();
            s.setTcpNoDelay(true);
            s.connect(new InetSocketAddress(HOST, PORT), CONNECT_TIMEOUT_MS);
            s.setSoTimeout(READ_TIMEOUT_MS);
            OutputStream out = s.getOutputStream();
            InputStream in = s.getInputStream();
            writeFrame(out, body);
            byte[] resp = readFrame(in);
            JSONObject jo = new JSONObject(new String(resp, "UTF-8"));
            r.ok = jo.optBoolean("ok", false);
            r.err = jo.optString("err", r.ok ? "" : "unknown");
            r.detail = jo.optString("detail", "");
        } catch (SocketTimeoutException te) {
            r.err = "timeout";
        } catch (ConnectException ce) {
            r.err = "connect_refused";
        } catch (IOException ioe) {
            r.err = "io_error";
        } catch (Throwable t) {
            r.err = "exception";
        } finally {
            if (s != null) {
                try { s.close(); } catch (IOException ignored) {}
            }
        }
        return r;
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
}