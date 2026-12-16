package com.p0.hostime;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

/**
 * Assembly fix (TK-S4-B integration): starts P0CatalogService at boot
 * so the catalog listens on 17003 before any IME interaction. Without
 * this the server only ran while the IME process happened to be up,
 * and the host manager's LIST failed on a cold system.
 */
public class BootReceiver extends BroadcastReceiver {
    private static final String TAG = "P0Boot";

    @Override
    public void onReceive(Context context, Intent intent) {
        if (intent == null || !Intent.ACTION_BOOT_COMPLETED.equals(intent.getAction())) {
            return;
        }
        try {
            context.startService(new Intent(context, P0CatalogService.class));
            Log.i(TAG, "catalog service start requested at boot");
        } catch (Throwable t) {
            Log.w(TAG, "catalog service start failed: " + t);
        }
    }
}
