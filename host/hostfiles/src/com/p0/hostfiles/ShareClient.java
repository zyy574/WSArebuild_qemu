package com.p0.hostfiles;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.Closeable;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * Client for p0mgr FileService (10.0.2.2:17007).
 * Frame = u32 LE bodyLen + body; body = u8 kind (0x01 CTRL JSON / 0x02 DATA) + payload.
 */
final class ShareClient {
    static final int KIND_CTRL = 0x01;
    static final int KIND_DATA = 0x02;
    static final int MAX_CHUNK = 262144;

    static final class ShareException extends IOException {
        final String code;
        ShareException(String code) {
            super(code);
            this.code = code;
        }
    }

    private ShareClient() {}

    static JSONObject ctrl(JSONObject req) throws IOException {
        Socket s = new Socket();
        try {
            s.connect(new InetSocketAddress(ShareConfig.host(), ShareConfig.port()), 3000);
            s.setSoTimeout(15000);
            s.setTcpNoDelay(true);
            InputStream in = s.getInputStream();
            OutputStream out = s.getOutputStream();
            putToken(req);
            writeCtrl(out, req);
            return readCtrlReply(in);
        } catch (JSONException e) {
            throw new IOException("json " + e.getMessage());
        } finally {
            closeQuietly(s);
        }
    }

    /** Control exchange on an already-open stream socket. */
    private static JSONObject ctrlOnStream(InputStream in, OutputStream out, JSONObject req) throws IOException {
        try {
            writeCtrl(out, req);
        } catch (JSONException e) {
            throw new IOException("json " + e.getMessage());
        }
        return readCtrlReply(in);
    }

    private static void putToken(JSONObject req) throws JSONException {
        req.put("token", ShareConfig.token());
    }

    static void writeCtrl(OutputStream out, JSONObject req) throws IOException, JSONException {
        byte[] payload = req.toString().getBytes("UTF-8");
        writeFrame(out, KIND_CTRL, payload);
    }

    static JSONObject readCtrlReply(InputStream in) throws IOException {
        int[] kind = new int[1];
        byte[] p = readFrame(in, kind);
        if (kind[0] != KIND_CTRL) throw new IOException("expected ctrl, kind=" + kind[0]);
        JSONObject j;
        try {
            j = new JSONObject(new String(p, "UTF-8"));
        } catch (Exception e) {
            throw new IOException("bad json reply");
        }
        if (!j.optBoolean("ok", false)) {
            throw new ShareException(j.optString("err", "io"));
        }
        return j;
    }

    private static void writeFrame(OutputStream os, int kind, byte[] payload) throws IOException {
        int len = 1 + payload.length;
        byte[] hdr = new byte[4];
        hdr[0] = (byte) len;
        hdr[1] = (byte) (len >>> 8);
        hdr[2] = (byte) (len >>> 16);
        hdr[3] = (byte) (len >>> 24);
        os.write(hdr);
        os.write(kind);
        if (payload.length > 0) os.write(payload);
        os.flush();
    }

    private static byte[] readFrame(InputStream is, int[] kindOut) throws IOException {
        byte[] hdr = new byte[4];
        readFully(is, hdr, 0, 4);
        int n = (hdr[0] & 0xff) | ((hdr[1] & 0xff) << 8) | ((hdr[2] & 0xff) << 16) | ((hdr[3] & 0xff) << 24);
        if (n <= 0 || n > (1024 * 1024 + 64)) throw new IOException("bad frame len " + n);
        byte[] body = new byte[n];
        readFully(is, body, 0, n);
        kindOut[0] = body[0] & 0xff;
        byte[] p = new byte[n - 1];
        if (n > 1) System.arraycopy(body, 1, p, 0, n - 1);
        return p;
    }

    private static void readFully(InputStream is, byte[] b, int off, int len) throws IOException {
        int done = 0;
        while (done < len) {
            int r = is.read(b, off + done, len - done);
            if (r <= 0) throw new EOFException("closed");
            done += r;
        }
    }

    static void closeQuietly(Closeable c) {
        try {
            if (c != null) c.close();
        } catch (Exception ignored) {
        }
    }

    /** One opened file = one TCP stream connection (host: p0mgr FileService). */
    static final class Stream implements Closeable {
        final String root;
        final String rel;
        final int sid;
        final boolean writable;
        private final Socket s;
        private final InputStream in;
        private final OutputStream out;
        private boolean closed;

        private Stream(String root, String rel, int sid, boolean writable, Socket s) throws IOException {
            this.root = root;
            this.rel = rel;
            this.sid = sid;
            this.writable = writable;
            this.s = s;
            this.in = s.getInputStream();
            this.out = s.getOutputStream();
        }

        static Stream open(String root, String rel, String mode, boolean trunc) throws IOException {
            Socket s = new Socket();
            boolean ok = false;
            try {
                s.connect(new InetSocketAddress(ShareConfig.host(), ShareConfig.port()), 3000);
                s.setSoTimeout(15000);
                s.setTcpNoDelay(true);
                InputStream in = s.getInputStream();
                OutputStream out = s.getOutputStream();
                JSONObject req = new JSONObject();
                req.put("v", 1);
                req.put("op", "open");
                req.put("root", root);
                req.put("path", rel);
                req.put("mode", mode);
                req.put("trunc", trunc);
                putToken(req);
                JSONObject r = ctrlOnStream(in, out, req);
                int sid = r.getInt("stream");
                Stream st = new Stream(root, rel, sid, !"r".equals(mode), s);
                ok = true;
                return st;
            } catch (JSONException e) {
                throw new IOException("json " + e.getMessage());
            } finally {
                if (!ok) closeQuietly(s);
            }
        }

        long statSize() throws IOException {
            JSONObject req = new JSONObject();
            try {
                req.put("op", "stat");
                req.put("root", root);
                req.put("path", rel);
            } catch (JSONException e) {
                throw new IOException("json");
            }
            JSONObject r = ctrl(req);
            JSONObject st = r.optJSONObject("st");
            return st == null ? -1 : parseLong(st.optString("size", "-1"), -1);
        }

        byte[] read(long off, int len) throws IOException {
            try {
                JSONObject req = new JSONObject();
                req.put("op", "read");
                req.put("off", Long.toString(off));
                req.put("len", Integer.toString(Math.min(len, MAX_CHUNK)));
                writeCtrl(out, req);
            } catch (JSONException e) {
                throw new IOException("json");
            }
            int[] kind = new int[1];
            byte[] p = readFrame(in, kind);
            if (kind[0] != KIND_DATA) {
                String code = "io";
                try {
                    code = new JSONObject(new String(p, "UTF-8")).optString("err", "io");
                } catch (Exception ignored) {
                }
                throw new ShareException(code);
            }
            if (p.length < 16) throw new IOException("short data frame");
            ByteBuffer bb = ByteBuffer.wrap(p).order(ByteOrder.LITTLE_ENDIAN);
            int sid2 = bb.getInt();
            bb.getLong();  // off
            int n = bb.getInt();
            if (sid2 != sid || n < 0 || 16 + n > p.length) throw new IOException("bad data frame");
            byte[] d = new byte[n];
            System.arraycopy(p, 16, d, 0, n);
            return d;
        }

        void write(long off, byte[] data, int dataOff, int len) throws IOException {
            if (!writable) throw new ShareException("read_only");
            ByteBuffer bb = ByteBuffer.allocate(16 + len).order(ByteOrder.LITTLE_ENDIAN);
            bb.putInt(sid);
            bb.putLong(off);
            bb.putInt(len);
            bb.put(data, dataOff, len);
            writeFrame(out, KIND_DATA, bb.array());
            readCtrlReply(in);
        }

        void fsync() throws IOException {
            try {
                JSONObject req = new JSONObject();
                req.put("op", "fsync");
                ctrlOnStream(in, out, req);
            } catch (JSONException e) {
                throw new IOException("json");
            }
        }

        @Override
        public void close() {
            if (closed) return;
            closed = true;
            try {
                JSONObject req = new JSONObject();
                req.put("op", "close");
                writeCtrl(out, req);
            } catch (Exception ignored) {
            }
            closeQuietly(s);
        }
    }

    static long parseLong(String s, long defv) {
        try {
            return Long.parseLong(s);
        } catch (Exception e) {
            return defv;
        }
    }
}