package com.p0.hostfiles;

import android.content.Context;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.ParcelFileDescriptor;
import android.os.ProxyFileDescriptorCallback;
import android.os.storage.StorageManager;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import android.provider.DocumentsContract.Root;
import android.provider.DocumentsProvider;
import android.system.ErrnoException;
import android.system.OsConstants;
import android.util.Log;
import android.webkit.MimeTypeMap;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.FileNotFoundException;
import java.io.IOException;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * SAF DocumentsProvider exposing enabled Windows folders (host p0mgr FileService 17007).
 * docId = "<rootId>:<percent-encoded relPath>" (relPath UTF-8, '/' separated, empty = root).
 */
public class P0ShareProvider extends DocumentsProvider {
    private static final String TAG = "P0Share";
    private static final String MIME_DIR = Document.MIME_TYPE_DIR;

    private static final String[] DEFAULT_ROOT_PROJECTION = new String[] {
        Root.COLUMN_ROOT_ID,
        Root.COLUMN_DOCUMENT_ID,
        Root.COLUMN_TITLE,
        Root.COLUMN_SUMMARY,
        Root.COLUMN_ICON,
        Root.COLUMN_FLAGS,
        Root.COLUMN_AVAILABLE_BYTES,
    };

    private static final String[] DEFAULT_DOCUMENT_PROJECTION = new String[] {
        Document.COLUMN_DOCUMENT_ID,
        Document.COLUMN_DISPLAY_NAME,
        Document.COLUMN_MIME_TYPE,
        Document.COLUMN_SIZE,
        Document.COLUMN_LAST_MODIFIED,
        Document.COLUMN_FLAGS,
    };

    private HandlerThread ioThread;
    private Handler ioHandler;

    @Override
    public boolean onCreate() {
        ioThread = new HandlerThread("p0share-io");
        ioThread.start();
        ioHandler = new Handler(ioThread.getLooper());
        return true;
    }

    // ---------------- docId encoding ----------------
    private static final String HEX = "0123456789ABCDEF";

    static String encodeDocId(String rootId, String rel) {
        StringBuilder sb = new StringBuilder(rootId);
        sb.append(':');
        try {
            byte[] b = rel.getBytes("UTF-8");
            for (byte x : b) {
                int c = x & 0xff;
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-'
                        || c == '_') {
                    sb.append((char) c);
                } else {
                    sb.append('%').append(HEX.charAt(c >> 4)).append(HEX.charAt(c & 15));
                }
            }
        } catch (Exception e) {
            // UTF-8 always available
        }
        return sb.toString();
    }

    static String[] splitDocId(String docId) throws FileNotFoundException {
        if (docId == null) throw new FileNotFoundException("null docId");
        int i = docId.indexOf(':');
        if (i <= 0) throw new FileNotFoundException("bad docId");
        String root = docId.substring(0, i);
        String enc = docId.substring(i + 1);
        java.io.ByteArrayOutputStream bos = new java.io.ByteArrayOutputStream(enc.length());
        int p = 0;
        while (p < enc.length()) {
            char c = enc.charAt(p);
            if (c == '%') {
                if (p + 2 >= enc.length()) throw new FileNotFoundException("bad docId escape");
                try {
                    bos.write(Integer.parseInt(enc.substring(p + 1, p + 3), 16));
                } catch (NumberFormatException e) {
                    throw new FileNotFoundException("bad docId hex");
                }
                p += 3;
            } else {
                bos.write((byte) c);
                p++;
            }
        }
        try {
            return new String[] {root, new String(bos.toByteArray(), "UTF-8")};
        } catch (Exception e) {
            throw new FileNotFoundException("bad docId utf8");
        }
    }

    private static String joinRel(String parent, String name) {
        return parent.isEmpty() ? name : parent + "/" + name;
    }

    // ---------------- cursor helpers ----------------
    private static MatrixCursor buildCursor(String[] projection, String[] defaults, List<Map<String, Object>> rows) {
        String[] cols = projection != null ? projection : defaults;
        MatrixCursor c = new MatrixCursor(cols);
        for (Map<String, Object> r : rows) {
            Object[] vals = new Object[cols.length];
            for (int i = 0; i < cols.length; i++) vals[i] = r.get(cols[i]);
            c.addRow(vals);
        }
        return c;
    }

    private static String mimeFor(String name, boolean isDir) {
        if (isDir) return MIME_DIR;
        int dot = name.lastIndexOf('.');
        if (dot >= 0 && dot + 1 < name.length()) {
            String ext = name.substring(dot + 1).toLowerCase();
            String m = MimeTypeMap.getSingleton().getMimeTypeFromExtension(ext);
            if (m != null && !m.isEmpty()) return m;
        }
        return "application/octet-stream";
    }

    private static boolean isRwRoot(String rootId) throws IOException {
        JSONObject req;
        try {
            req = new JSONObject();
            req.put("op", "roots");
        } catch (Exception e) {
            throw new IOException("json");
        }
        JSONObject r = ShareClient.ctrl(req);
        JSONArray arr = r.optJSONArray("roots");
        if (arr == null) return false;
        for (int i = 0; i < arr.length(); i++) {
            JSONObject o = arr.optJSONObject(i);
            if (o != null && rootId.equals(o.optString("id"))) {
                return "rw".equals(o.optString("mode", "ro"));
            }
        }
        throw new ShareClient.ShareException("no_root");
    }

    private Map<String, Object> docRow(String rootId, String rel, JSONObject st) throws IOException {
        boolean isDir = st.optBoolean("isDir", false);
        String name = st.optString("name", "");
        long size = ShareClient.parseLong(st.optString("size", "0"), 0);
        long mtime = ShareClient.parseLong(st.optString("mtimeMs", "0"), 0);
        boolean rw = isRwRoot(rootId);
        int flags;
        if (rel.isEmpty()) {
            flags = rw ? Document.FLAG_DIR_SUPPORTS_CREATE : 0;
        } else if (rw) {
            if (isDir) {
                flags = Document.FLAG_DIR_SUPPORTS_CREATE | Document.FLAG_SUPPORTS_RENAME | Document.FLAG_SUPPORTS_DELETE;
            } else {
                flags = Document.FLAG_SUPPORTS_WRITE | Document.FLAG_SUPPORTS_RENAME | Document.FLAG_SUPPORTS_DELETE;
            }
        } else {
            flags = 0;
        }
        Map<String, Object> row = new LinkedHashMap<String, Object>();
        row.put(Document.COLUMN_DOCUMENT_ID, encodeDocId(rootId, rel));
        row.put(Document.COLUMN_DISPLAY_NAME, name);
        row.put(Document.COLUMN_MIME_TYPE, mimeFor(name, isDir));
        row.put(Document.COLUMN_SIZE, Long.valueOf(size));
        row.put(Document.COLUMN_LAST_MODIFIED, Long.valueOf(mtime));
        row.put(Document.COLUMN_FLAGS, Integer.valueOf(flags));
        return row;
    }

    private static JSONObject statReq(String root, String rel) throws IOException {
        try {
            JSONObject req = new JSONObject();
            req.put("op", "stat");
            req.put("root", root);
            req.put("path", rel);
            return req;
        } catch (Exception e) {
            throw new IOException("json");
        }
    }

    // ---------------- DocumentsProvider ----------------
    @Override
    public Cursor queryRoots(String[] projection) {
        List<Map<String, Object>> rows = new ArrayList<Map<String, Object>>();
        try {
            if (ShareConfig.ready()) {
                JSONObject req = new JSONObject();
                req.put("op", "roots");
                JSONObject r = ShareClient.ctrl(req);
                JSONArray arr = r.optJSONArray("roots");
                if (arr != null) {
                    for (int i = 0; i < arr.length(); i++) {
                        JSONObject o = arr.optJSONObject(i);
                        if (o == null) continue;
                        String id = o.optString("id", "");
                        if (id.isEmpty()) continue;
                        boolean rw = "rw".equals(o.optString("mode", "ro"));
                        Map<String, Object> row = new LinkedHashMap<String, Object>();
                        row.put(Root.COLUMN_ROOT_ID, id);
                        row.put(Root.COLUMN_DOCUMENT_ID, encodeDocId(id, ""));
                        row.put(Root.COLUMN_TITLE, o.optString("name", id));
                        row.put(Root.COLUMN_SUMMARY, "Windows 文件夹");
                        row.put(Root.COLUMN_ICON, Integer.valueOf(0));
                        row.put(Root.COLUMN_FLAGS, Integer.valueOf(Root.FLAG_LOCAL_ONLY | Root.FLAG_SUPPORTS_IS_CHILD
                                | (rw ? Root.FLAG_SUPPORTS_CREATE : 0)));
                        row.put(Root.COLUMN_AVAILABLE_BYTES,
                                Long.valueOf(ShareClient.parseLong(o.optString("availBytes", "0"), 0)));
                        rows.add(row);
                    }
                }
            } else {
                Log.i(TAG, "queryRoots config missing");
            }
        } catch (Exception e) {
            Log.w(TAG, "queryRoots fail " + e);
        }
        Log.i(TAG, "queryRoots roots=" + rows.size());
        return buildCursor(projection, DEFAULT_ROOT_PROJECTION, rows);
    }

    @Override
    public Cursor queryDocument(String documentId, String[] projection) throws FileNotFoundException {
        List<Map<String, Object>> rows = new ArrayList<Map<String, Object>>();
        String[] parts = splitDocId(documentId);
        try {
            JSONObject r = ShareClient.ctrl(statReq(parts[0], parts[1]));
            JSONObject st = r.optJSONObject("st");
            if (st != null) rows.add(docRow(parts[0], parts[1], st));
        } catch (Exception e) {
            Log.w(TAG, "queryDocument fail " + e);
            throw new FileNotFoundException(e.getMessage());
        }
        return buildCursor(projection, DEFAULT_DOCUMENT_PROJECTION, rows);
    }

    @Override
    public Cursor queryChildDocuments(String parentDocumentId, String[] projection, String sortOrder) {
        List<Map<String, Object>> rows = new ArrayList<Map<String, Object>>();
        try {
            String[] parts = splitDocId(parentDocumentId);
            JSONObject req = new JSONObject();
            req.put("op", "list");
            req.put("root", parts[0]);
            req.put("path", parts[1]);
            JSONObject r = ShareClient.ctrl(req);
            JSONArray arr = r.optJSONArray("entries");
            boolean rw = isRwRoot(parts[0]);
            if (arr != null) {
                for (int i = 0; i < arr.length(); i++) {
                    JSONObject o = arr.optJSONObject(i);
                    if (o == null) continue;
                    String name = o.optString("name", "");
                    if (name.isEmpty()) continue;
                    boolean isDir = o.optBoolean("isDir", false);
                    String rel = joinRel(parts[1], name);
                    Map<String, Object> row = new LinkedHashMap<String, Object>();
                    row.put(Document.COLUMN_DOCUMENT_ID, encodeDocId(parts[0], rel));
                    row.put(Document.COLUMN_DISPLAY_NAME, name);
                    row.put(Document.COLUMN_MIME_TYPE, mimeFor(name, isDir));
                    row.put(Document.COLUMN_SIZE, Long.valueOf(ShareClient.parseLong(o.optString("size", "0"), 0)));
                    row.put(Document.COLUMN_LAST_MODIFIED,
                            Long.valueOf(ShareClient.parseLong(o.optString("mtimeMs", "0"), 0)));
                    int flags = 0;
                    if (rw) {
                        flags = Document.FLAG_SUPPORTS_RENAME | Document.FLAG_SUPPORTS_DELETE
                                | (isDir ? Document.FLAG_DIR_SUPPORTS_CREATE : Document.FLAG_SUPPORTS_WRITE);
                    }
                    row.put(Document.COLUMN_FLAGS, Integer.valueOf(flags));
                    rows.add(row);
                }
            }
        } catch (Exception e) {
            Log.w(TAG, "queryChildDocuments fail " + e);
        }
        return buildCursor(projection, DEFAULT_DOCUMENT_PROJECTION, rows);
    }

    @Override
    public boolean isChildDocument(String parentDocumentId, String documentId) {
        try {
            String[] p = splitDocId(parentDocumentId);
            String[] d = splitDocId(documentId);
            if (!p[0].equals(d[0])) return false;
            if (p[1].isEmpty()) return !d[1].isEmpty();
            return d[1].startsWith(p[1] + "/");
        } catch (Exception e) {
            return false;
        }
    }

    @Override
    public String getDocumentType(String documentId) throws FileNotFoundException {
        String[] parts = splitDocId(documentId);
        try {
            JSONObject r = ShareClient.ctrl(statReq(parts[0], parts[1]));
            JSONObject st = r.optJSONObject("st");
            if (st != null) return mimeFor(st.optString("name", ""), st.optBoolean("isDir", false));
        } catch (Exception e) {
            throw new FileNotFoundException(e.getMessage());
        }
        return "application/octet-stream";
    }

    @Override
    public ParcelFileDescriptor openDocument(String documentId, String mode, android.os.CancellationSignal signal)
            throws FileNotFoundException {
        String[] parts = splitDocId(documentId);
        String hostMode;
        int pfdMode;
        boolean trunc = false;
        if ("r".equals(mode)) {
            hostMode = "r";
            pfdMode = ParcelFileDescriptor.MODE_READ_ONLY;
        } else if ("w".equals(mode) || "wt".equals(mode)) {
            hostMode = "w";
            trunc = true;
            pfdMode = ParcelFileDescriptor.MODE_WRITE_ONLY;
        } else if ("wa".equals(mode)) {
            hostMode = "rw";
            pfdMode = ParcelFileDescriptor.MODE_READ_WRITE;
        } else if ("rwt".equals(mode)) {
            hostMode = "rw";
            trunc = true;
            pfdMode = ParcelFileDescriptor.MODE_READ_WRITE;
        } else {
            hostMode = "rw";
            pfdMode = ParcelFileDescriptor.MODE_READ_WRITE;
        }
        ShareClient.Stream st;
        long size = -1;
        try {
            size = ShareClient.parseLong(
                    ShareClient.ctrl(statReq(parts[0], parts[1])).optJSONObject("st").optString("size", "-1"), -1);
        } catch (Exception ignored) {
        }
        try {
            st = ShareClient.Stream.open(parts[0], parts[1], hostMode, trunc);
        } catch (Exception e) {
            Log.w(TAG, "open fail err=" + e.getMessage());
            throw new FileNotFoundException("P0Share: " + e.getMessage());
        }
        Log.i(TAG, "open ok=1 id=" + parts[0] + ":" + parts[1].length() + " mode=" + mode);
        try {
            StorageManager sm = (StorageManager) getContext().getSystemService(Context.STORAGE_SERVICE);
            return sm.openProxyFileDescriptor(pfdMode, new FdCallback(st, size), ioHandler);
        } catch (Exception e) {
            st.close();
            Log.w(TAG, "openProxyFileDescriptor fail " + e);
            throw new FileNotFoundException("P0Share: " + e.getMessage());
        }
    }

    @Override
    public String createDocument(String parentDocumentId, String mimeType, String displayName)
            throws FileNotFoundException {
        String[] parts = splitDocId(parentDocumentId);
        String rel = joinRel(parts[1], displayName);
        try {
            JSONObject req = new JSONObject();
            req.put("op", "create");
            req.put("root", parts[0]);
            req.put("path", rel);
            req.put("kind", MIME_DIR.equals(mimeType) ? "dir" : "file");
            ShareClient.ctrl(req);
            return encodeDocId(parts[0], rel);
        } catch (ShareClient.ShareException e) {
            if ("exists".equals(e.code)) throw new FileNotFoundException("P0Share: exists");
            throw new FileNotFoundException("P0Share: " + e.code);
        } catch (Exception e) {
            throw new FileNotFoundException("P0Share: " + e.getMessage());
        }
    }

    @Override
    public String renameDocument(String documentId, String displayName) throws FileNotFoundException {
        String[] parts = splitDocId(documentId);
        String parent = "";
        int slash = parts[1].lastIndexOf('/');
        if (slash >= 0) parent = parts[1].substring(0, slash);
        String to = joinRel(parent, displayName);
        try {
            JSONObject req = new JSONObject();
            req.put("op", "rename");
            req.put("root", parts[0]);
            req.put("from", parts[1]);
            req.put("to", to);
            req.put("replace", false);
            ShareClient.ctrl(req);
            return encodeDocId(parts[0], to);
        } catch (ShareClient.ShareException e) {
            if ("exists".equals(e.code)) throw new FileNotFoundException("P0Share: exists");
            throw new FileNotFoundException("P0Share: " + e.code);
        } catch (Exception e) {
            throw new FileNotFoundException("P0Share: " + e.getMessage());
        }
    }

    @Override
    public void deleteDocument(String documentId) throws FileNotFoundException {
        String[] parts = splitDocId(documentId);
        try {
            JSONObject st = ShareClient.ctrl(statReq(parts[0], parts[1])).optJSONObject("st");
            boolean isDir = st != null && st.optBoolean("isDir", false);
            JSONObject req = new JSONObject();
            req.put("op", isDir ? "rmdir" : "unlink");
            req.put("root", parts[0]);
            req.put("path", parts[1]);
            ShareClient.ctrl(req);
        } catch (Exception e) {
            throw new FileNotFoundException("P0Share: " + e.getMessage());
        }
    }

    // ---------------- proxy fd callback ----------------
    private static ErrnoException eio(Exception e) {
        ErrnoException ee = new ErrnoException("P0Share:" + e.getMessage(), OsConstants.EIO);
        return ee;
    }

    private static final class FdCallback extends ProxyFileDescriptorCallback {
        private final ShareClient.Stream st;
        private long size;

        FdCallback(ShareClient.Stream st, long size) {
            this.st = st;
            this.size = size;
        }

        @Override
        public long onGetSize() throws ErrnoException {
            try {
                long n = st.statSize();
                if (n >= 0) size = n;
                return size < 0 ? 0 : size;
            } catch (Exception e) {
                throw eio(e);
            }
        }

        @Override
        public int onRead(long offset, int count, byte[] data) throws ErrnoException {
            try {
                int done = 0;
                while (done < count) {
                    int want = Math.min(ShareClient.MAX_CHUNK, count - done);
                    byte[] chunk = st.read(offset + done, want);
                    if (chunk.length == 0) break;
                    System.arraycopy(chunk, 0, data, done, chunk.length);
                    done += chunk.length;
                    if (chunk.length < want) break;
                }
                return done;
            } catch (Exception e) {
                throw eio(e);
            }
        }

        @Override
        public int onWrite(long offset, int count, byte[] data) throws ErrnoException {
            try {
                int done = 0;
                while (done < count) {
                    int n = Math.min(ShareClient.MAX_CHUNK, count - done);
                    st.write(offset + done, data, done, n);
                    done += n;
                }
                return count;
            } catch (Exception e) {
                throw eio(e);
            }
        }

        @Override
        public void onFsync() throws ErrnoException {
            try {
                st.fsync();
            } catch (Exception e) {
                throw eio(e);
            }
        }

        @Override
        public void onRelease() {
            st.close();
        }
    }
}