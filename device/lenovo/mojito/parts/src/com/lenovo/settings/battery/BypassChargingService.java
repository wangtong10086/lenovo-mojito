/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.battery;

import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.IBinder;

/** Follow the sticky battery snapshot and subsequent power changes without polling. */
public class BypassChargingService extends Service {
    private boolean mShuttingDown;
    private final BroadcastReceiver mBatteryReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            if (Intent.ACTION_SHUTDOWN.equals(intent.getAction())) {
                mShuttingDown = true;
                BypassChargingManager.releaseForShutdown(context);
            } else if (!mShuttingDown && Intent.ACTION_BATTERY_CHANGED.equals(intent.getAction())) {
                BypassChargingManager.update(context, BypassChargingManager.manual(context),
                        BypassChargingManager.limit(context), intent);
            }
        }
    };

    @Override
    public void onCreate() {
        super.onCreate();
        IntentFilter filter = new IntentFilter(Intent.ACTION_BATTERY_CHANGED);
        filter.addAction(Intent.ACTION_SHUTDOWN);
        // Both broadcasts are protected. The sticky intent is delivered to the receiver.
        registerReceiver(mBatteryReceiver, filter);
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (!BypassChargingManager.needsService(this)) {
            stopSelf(startId);
            return START_NOT_STICKY;
        }
        return START_STICKY;
    }

    @Override
    public void onDestroy() {
        unregisterReceiver(mBatteryReceiver);
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
