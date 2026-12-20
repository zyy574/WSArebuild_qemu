package com.p0.hostime;

import android.inputmethodservice.InputMethodService;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.KeyEvent;
import android.view.View;
import android.view.inputmethod.InputConnection;
import android.widget.TextView;

import java.io.BufferedInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * P0 HostIME: receives committed text from the host (Windows IME
 * results) over a TCP connection to the QEMU instance (slirp host
 * alias 10.0.2.2:17001) and commits it into the currently focused
 * editor. Frame format: 4-byte little-endian length + UTF-8 bytes.
 * The QEMU side listener is started by the gfx host process.
 */
public class P0HostIme extends InputMethodService {
    private static final String TAG = "P0HostIME";
    private static final String HOST = "10.0.2.2";
    private static final int PORT = 17001;
    private static final int MAX_FRAME = 65536;

    private static final Handler sMain = new Handler(Looper.getMainLooper());
    /** InputMethodService can be destroyed and recreated while this process
     *  (and the static connection thread) stays alive.  The thread must
     *  always commit through the *current* service instance; an old
     *  instance's InputConnection is stale and silently drops text. */
    private static volatile P0HostIme sInstance;
    private volatile Socket mSocket;
    private static volatile boolean sStop;
    private static final AtomicBoolean sStarted = new AtomicBoolean(false);
    /** Catalog service (TCP 17003) is process-scoped like the 17001
     *  channel, but tracked separately so a 17001 lifetime change can
     *  never start/stop it twice. */
    private static final AtomicBoolean sCatalogStarted = new AtomicBoolean(false);
    private P0CatalogServer mCatalog;

    @Override
    public void onCreate() {
        super.onCreate();
        sInstance = this;
        Log.i(TAG, "onCreate instance=0x" + Integer.toHexString(System.identityHashCode(this)));
        // Catalog service first: it must come up even when the 17001
        // connection thread is already running (early return below).
        // Wrapped so a catalog failure can never break the IME.
        try {
            if (sCatalogStarted.compareAndSet(false, true)) {
                mCatalog = new P0CatalogServer(this);
                mCatalog.start();
            }
        } catch (Throwable t) {
            Log.w(TAG, "catalog server start failed: " + t);
        }
        if (!sStarted.compareAndSet(false, true)) {
            Log.i(TAG, "connection thread already running");
            return;
        }
        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                connectLoop();
            }
        }, "p0hostime-conn");
        t.setDaemon(true);
        t.start();
    }

    @Override
    public void onDestroy() {
        Log.i(TAG, "onDestroy instance=0x" + Integer.toHexString(System.identityHashCode(this)));
        if (sInstance == this) {
            sInstance = null;
        }
        // Connection thread is process-lifetime (guarded by sStarted);
        // closing the socket here made a recreated service instance
        // kill the shared connection ("Socket closed" churn).
        super.onDestroy();
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        Log.i(TAG, "keyDown code=" + keyCode + " t=" + android.os.SystemClock.uptimeMillis()
                + " repeat=" + event.getRepeatCount());
        // Fix for the probe-verified bug (P-K1): hardware KEYCODE_DEL was
        // swallowed (same injection path deletes fine under LatinIME).
        // Chosen option is the explicit forward: deleteSurroundingText(1,0)
        // + return true. The pass-through alternative (release the key back
        // to default dispatch) was rejected because under this IME the
        // event never reaches the editor, so releasing it deletes nothing.
        // Trade-off: deletes exactly one character per key event, ignoring
        // selection range and any composing span; held-key repeats arrive as
        // repeated onKeyDown calls and therefore keep deleting one char at a
        // time, which matches the hardware backspace behaviour users expect.
        if (keyCode == KeyEvent.KEYCODE_DEL) {
            InputConnection ic = getCurrentInputConnection();
            if (ic != null) {
                ic.deleteSurroundingText(1, 0);
                return true;
            }
        }
        return super.onKeyDown(keyCode, event);
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent event) {
        Log.i(TAG, "keyUp code=" + keyCode + " t=" + android.os.SystemClock.uptimeMillis());
        return super.onKeyUp(keyCode, event);
    }

    @Override
    public View onCreateInputView() {
        TextView tv = new TextView(this);
        tv.setText("P0 HostIME");
        tv.setTextSize(14f);
        return tv;
    }

    private void connectLoop() {
        while (!sStop) {
            Socket s = new Socket();
            try {
                s.connect(new InetSocketAddress(HOST, PORT), 5000);
                s.setTcpNoDelay(true);
                mSocket = s;
                Log.i(TAG, "connected to host " + HOST + ":" + PORT);
                readLoop(s);
            } catch (IOException e) {
                Log.w(TAG, "connect/read failed: " + e.getMessage());
            } finally {
                try {
                    s.close();
                } catch (IOException ignored) {
                }
                if (mSocket == s) {
                    mSocket = null;
                }
            }
            if (!sStop) {
                try {
                    Thread.sleep(3000);
                } catch (InterruptedException e) {
                    break;
                }
            }
        }
    }

    private void readLoop(Socket s) throws IOException {
        InputStream in = new BufferedInputStream(s.getInputStream());
        byte[] lenBuf = new byte[4];
        while (!sStop) {
            readFully(in, lenBuf, 0, 4);
            int len = (lenBuf[0] & 0xFF)
                    | ((lenBuf[1] & 0xFF) << 8)
                    | ((lenBuf[2] & 0xFF) << 16)
                    | ((lenBuf[3] & 0xFF) << 24);
            if (len <= 0 || len > MAX_FRAME) {
                Log.w(TAG, "bad frame length " + len);
                break;
            }
            Log.i(TAG, "frame header len=" + len);
            byte[] body = new byte[len];
            readFully(in, body, 0, len);
            Log.i(TAG, "frame body received");
            final String text;
            try {
                text = new String(body, "UTF-8");
            } catch (java.io.UnsupportedEncodingException e) {
                Log.w(TAG, "utf8 decode failed");
                break;
            }
            sMain.post(new Runnable() {
                @Override
                public void run() {
                    // Re-check: socket may have been replaced, but the
                    // text was valid when received; commit anyway.
                    // Always route through the live service instance.
                    P0HostIme cur = sInstance;
                    if (cur == null) {
                        Log.w(TAG, "no active IME instance, dropping: " + text);
                        return;
                    }
                    cur.commit(text);
                }
            });
        }
    }

    private void commit(String text) {
        InputConnection ic = getCurrentInputConnection();
        if (ic == null) {
            Log.w(TAG, "no current input connection, dropping: " + text);
            return;
        }
        Log.i(TAG, "commitText -> " + text);
        ic.commitText(text, 1);
        Log.i(TAG, "committed: " + text);
    }

    private static void readFully(InputStream in, byte[] buf, int off, int len)
            throws IOException {
        int got = 0;
        while (got < len) {
            int n = in.read(buf, off + got, len - got);
            if (n < 0) {
                throw new EOFException("stream closed");
            }
            got += n;
        }
    }

    private void closeSocket() {
        Socket s = mSocket;
        if (s != null) {
            try {
                s.close();
            } catch (IOException ignored) {
            }
        }
    }
}
