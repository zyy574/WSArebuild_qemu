package com.p0.hostime;

import android.app.Service;
import android.content.Intent;
import android.os.IBinder;
import android.util.Log;

/**
 * Assembly fix (TK-S4-B integration): keeps the catalog server alive
 * from boot, independent of the IME process lifecycle. The IME service
 * (P0HostIme.onCreate) also starts the same server; the process-wide
 * guard in P0CatalogServer.start() ensures exactly one listener.
 * Started by BootReceiver on BOOT_COMPLETED; START_STICKY so the
 * system recreates it if killed.
 */
public class P0CatalogService extends Service {
    private static final String TAG = "P0CatalogSvc";
    private P0CatalogServer mCatalog;

    @Override
    public void onCreate() {
        super.onCreate();
        try {
            mCatalog = new P0CatalogServer(this);
            mCatalog.start();
            Log.i(TAG, "catalog service created, server starting");
        } catch (Throwable t) {
            Log.w(TAG, "catalog service start failed: " + t);
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        return START_STICKY;
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
