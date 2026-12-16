package com.p0.hostime;

import android.app.Activity;
import android.os.Bundle;
import android.os.SystemClock;
import android.text.Editable;
import android.text.TextWatcher;
import android.util.Log;
import android.view.Choreographer;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.BufferedWriter;
import java.io.File;
import java.io.FileWriter;

/** Minimal editor surface for HostIME testing: one EditText that
 *  grabs focus on launch so the IME binds immediately. */
public class TestActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        final EditText edit = new EditText(this);
        edit.setHint("P0 HostIME test - committed text appears here");
        edit.setTextSize(20f);
        edit.setCursorVisible(false);
        edit.addTextChangedListener(new TextWatcher() {
            @Override
            public void afterTextChanged(Editable s) {
                Log.i("P0HostIME-Test", "textChanged t=" + android.os.SystemClock.uptimeMillis()
                        + " len=" + s.length() + " text=" + s.toString());
            }
            @Override public void beforeTextChanged(CharSequence s, int st, int c, int a) {}
            @Override public void onTextChanged(CharSequence s, int st, int b, int c2) {}
        });
        root.addView(edit, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT));
        /* Per-frame guest-uptime clock: every instance renders the same
         * source clock, so cross-display reading differences at one
         * instant are exactly the relative display lags (no start sync
         * needed).  Used to measure follower display delay. */
        final TextView clock = new TextView(this);
        clock.setTextSize(28f);
        root.addView(clock, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT));
        Log.i("P0HostIME-Test", "create t=" + SystemClock.uptimeMillis());
        /* Frame log for automated per-stage latency analysis: per
         * Choreographer callback, record (displayId, frameTimeNanos,
         * uptimeMillis) to files/frames.log.  Touching
         * /data/local/tmp/clockstop stops clock text updates (idle /
         * blink-only capture phase). */
        final int dispId = getDisplay() != null ? getDisplay().getDisplayId() : -1;
        final BufferedWriter frameLog;
        BufferedWriter bw = null;
        try {
            bw = new BufferedWriter(new FileWriter(new File(getFilesDir(), "frames.log"), true));
        } catch (Exception e) {
            Log.e("P0HostIME-Test", "frame log open failed", e);
        }
        frameLog = bw;
        Choreographer.getInstance().postFrameCallback(new Choreographer.FrameCallback() {
            long count = 0;
            boolean stopped = false;
            @Override public void doFrame(long frameTimeNanos) {
                count++;
                if (count % 60 == 1) {
                    stopped = new File("/data/local/tmp/clockstop").exists();
                }
                if (frameLog != null) {
                    try {
                        frameLog.write("F " + dispId + " " + frameTimeNanos + " "
                                + SystemClock.uptimeMillis() + "\n");
                        if (count % 120 == 0) frameLog.flush();
                    } catch (Exception ignored) {}
                }
                /* Clock text update removed: the page must stay static
                 * when idle so low-frame-rate tail latency (typing stop)
                 * can be observed without continuous animation masking. */
                Choreographer.getInstance().postFrameCallback(this);
            }
        });
        setContentView(root);
        edit.post(new Runnable() {
            @Override
            public void run() {
                edit.requestFocus();
            }
        });
    }
}
