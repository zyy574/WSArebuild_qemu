package com.p0.hostfiles;

import android.app.Activity;
import android.os.Bundle;
import android.view.Gravity;
import android.widget.ScrollView;
import android.widget.TextView;

import org.json.JSONArray;
import org.json.JSONObject;

/** Diagnostics page: config / connection / roots. No write access, safe to open anytime. */
public class ShareStatusActivity extends Activity {
    private TextView tv;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        tv = new TextView(this);
        tv.setPadding(48, 48, 48, 48);
        tv.setTextSize(16);
        tv.setGravity(Gravity.START);
        ScrollView sv = new ScrollView(this);
        sv.addView(tv);
        setContentView(sv);
        tv.setText("P0 文件共享\n检查中…");
        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                final String text = collect();
                runOnUiThread(new Runnable() {
                    @Override
                    public void run() {
                        tv.setText(text);
                    }
                });
            }
        }, "p0share-status");
        t.setDaemon(true);
        t.start();
    }

    private String collect() {
        StringBuilder sb = new StringBuilder();
        sb.append("P0 文件共享\n");
        boolean ready = ShareConfig.ready();
        sb.append("配置: ").append(ready ? "已就绪" : "缺失（管理器未连接）")
                .append("  port=").append(ShareConfig.port()).append('\n');
        if (!ready) return sb.toString();
        try {
            JSONObject req = new JSONObject();
            req.put("op", "roots");
            JSONObject r = ShareClient.ctrl(req);
            JSONArray arr = r.optJSONArray("roots");
            int n = arr == null ? 0 : arr.length();
            sb.append("连接: OK  根数量: ").append(n).append('\n');
            for (int i = 0; i < n; i++) {
                JSONObject o = arr.getJSONObject(i);
                sb.append(" - ").append(o.optString("name")).append(" [").append(o.optString("mode"))
                        .append("] id=").append(o.optString("id")).append('\n');
            }
        } catch (Exception e) {
            sb.append("连接: 失败 ").append(e).append('\n');
        }
        return sb.toString();
    }
}