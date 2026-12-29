/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.peripheral;

import android.Manifest;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.bluetooth.BluetoothAdapter;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.os.UserHandle;
import android.text.TextUtils;
import android.util.Log;
import android.util.TypedValue;
import android.view.Display;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;

import androidx.preference.PreferenceManager;

import com.lenovo.settings.R;

import java.util.concurrent.CopyOnWriteArrayList;

/**
 * Pure-native Material 3 top-pill stylus status popup controller matching stock ZUXOS 2.5.10.076:
 * <ul>
 *   <li>Receives authoritative kernel {@code UEVENT_TO=PEN_FRAMEWORK} events bridged from
 *       {@code system_server} ({@code com.lenovo.settings.ACTION_PEN_UEVENT}):
 *       {@code TYPE=QI} ({@code ATTACHED}, {@code LEVEL}, {@code CHARGING_STATE}, {@code PEN_TYPE},
 *       {@code MAC}) and {@code TYPE=HALL} ({@code WRONGLOCATION=ENTER|EXIT}).</li>
 *   <li>ZERO {@code cps_wls_tx} sysfs polling (eliminates kernel {@code pr_err} floods, truncated
 *       KASLR pointer ints, stuck {@code calibrate=1}, and fake {@code capacity=0} detach alerts).</li>
 *   <li>Receives live Bluetooth connection &amp; BLE GATT {@code 0x180F}/{@code 0x2A19} battery
 *       updates from {@link PenBleGattController}.</li>
 *   <li>Overlay pills ALWAYS set {@link WindowManager.LayoutParams#FLAG_NOT_TOUCHABLE}, coalesce
 *       queued shows, and unconditionally remove any existing view without gating on
 *       {@code isAttachedToWindow()} — guaranteeing zero leaked overlay windows and zero touch
 *       interception.</li>
 * </ul>
 */
public final class StylusPopupController {

    private static final String TAG = "LenovoStylusPopup";

    public static final String PREF_POPUP_ENABLED = "stylus_popup_enabled";

    private static final String CHANNEL_LOW_BATTERY = "stylus_low_battery";
    private static final int NOTIF_ID_LOW_BATTERY = 0x186a8;

    private static final long PILL_DURATION_MS = 3500L;
    private static final long PILL_WARNING_DURATION_MS = 4500L;

    public interface DockEventListener {
        void onWirelessDockChanged(boolean docked, boolean becameFull, String chargingState,
                String mac);
        void onTouchInformationReceived(String touchInfoHex);
    }

    public interface LiveStateListener {
        void onStylusLiveStateChanged(StylusLiveState state);
    }

    /** Immutable snapshot published to {@link StylusSettingsFragment} with zero sysfs polling. */
    public static final class StylusLiveState {
        public final boolean btConnected;
        public final String btPenName;
        public final int bleBatteryPct;     // 1..100 or -1
        public final boolean docked;
        public final String chargingState;  // Charging, Full, Notcharging, Hot_Notcharging, Cold_Notcharging, BatteryOverLow, Unknown
        public final int dockBatteryPct;    // 1..100 or -1
        public final boolean misaligned;
        public final boolean penWritingActive; // true = TDDI active <=120Hz + HighReportRate=0

        public StylusLiveState(boolean btConnected, String btPenName, int bleBatteryPct,
                boolean docked, String chargingState, int dockBatteryPct, boolean misaligned,
                boolean penWritingActive) {
            this.btConnected = btConnected;
            this.btPenName = btPenName;
            this.bleBatteryPct = bleBatteryPct;
            this.docked = docked;
            this.chargingState = chargingState != null ? chargingState : "";
            this.dockBatteryPct = dockBatteryPct;
            this.misaligned = misaligned;
            this.penWritingActive = penWritingActive;
        }
    }

    private static final CopyOnWriteArrayList<LiveStateListener> sStateListeners =
            new CopyOnWriteArrayList<>();
    private static volatile StylusLiveState sLatestState =
            new StylusLiveState(false, null, -1, false, "", -1, false, false);

    public static StylusLiveState getLatestState() {
        return sLatestState;
    }

    public static void addStateListener(LiveStateListener listener) {
        if (listener != null && !sStateListeners.contains(listener)) {
            sStateListeners.add(listener);
        }
    }

    public static void removeStateListener(LiveStateListener listener) {
        if (listener != null) {
            sStateListeners.remove(listener);
        }
    }

    public static void requestCachedUEventState(Context context) {
        try {
            Intent req = new Intent(PenButtonActions.ACTION_PEN_REQUEST_STATE);
            req.setPackage("android");
            req.addFlags(Intent.FLAG_RECEIVER_REGISTERED_ONLY);
            context.sendBroadcastAsUser(
                    req, UserHandle.ALL, Manifest.permission.INTERNAL_SYSTEM_WINDOW);
        } catch (RuntimeException e) {
            Log.w(TAG, "Unable to request cached pen uevent state", e);
        }
    }

    private final Context mContext;
    private final Handler mHandler;
    private final WindowManager mWindowManager;
    private final PowerManager mPowerManager;
    private final NotificationManager mNotificationManager;
    private final SharedPreferences mPrefs;
    private final DockEventListener mDockListener;

    private boolean mStarted;
    private boolean mHasDockState;
    private boolean mDocked;
    private boolean mFull;
    private boolean mMisaligned;
    private boolean mTempFault;
    private boolean mPenWritingActive;
    private String mChargingState = "";
    private String mLastReportedMac = "";
    private int mDockBatteryPct = -1;     // strictly 1..100 when valid
    private int mLastValidBatteryPct = -1; // strictly 1..100, never overwritten by 0 on detach

    private boolean mBtConnected;
    private String mBtPenName;
    private int mBleBatteryPct = -1;      // strictly 1..100 when valid

    private boolean mLow20Notified;
    private boolean mLow5Notified;
    private boolean mDockLowNotified;

    private View mOverlayView;
    private boolean mOverlayAdded;
    private Runnable mPendingShowRunnable;

    private final Runnable mDismissRunnable = this::dismissOverlayImmediate;

    private final BroadcastReceiver mUEventReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            if (intent == null || !PenButtonActions.ACTION_PEN_UEVENT.equals(intent.getAction())) {
                return;
            }
            handlePenUEventIntent(intent);
        }
    };

    public StylusPopupController(Context context, DockEventListener dockListener) {
        mContext = context.getApplicationContext();
        mHandler = new Handler(Looper.getMainLooper());
        mWindowManager = mContext.getSystemService(WindowManager.class);
        mPowerManager = mContext.getSystemService(PowerManager.class);
        mNotificationManager = mContext.getSystemService(NotificationManager.class);
        mPrefs = PreferenceManager.getDefaultSharedPreferences(mContext);
        mDockListener = dockListener;
    }

    public boolean isWirelessDocked() {
        return mDocked;
    }

    public boolean hasDockState() {
        return mHasDockState;
    }

    public void setPenWritingActive(boolean active) {
        mHandler.post(() -> {
            if (mPenWritingActive != active) {
                mPenWritingActive = active;
                publishLiveState();
            }
        });
    }

    public boolean isPopupEnabled() {
        return mPrefs.getBoolean(PREF_POPUP_ENABLED, true);
    }

    public void start() {
        if (mStarted) {
            return;
        }
        mStarted = true;
        ensureNotificationChannel();
        // Clear any stale low-battery alert left over from earlier builds on service startup.
        cancelLowBatteryNotification();

        IntentFilter filter = new IntentFilter(PenButtonActions.ACTION_PEN_UEVENT);
        mContext.registerReceiverAsUser(
                mUEventReceiver, UserHandle.ALL, filter,
                Manifest.permission.INTERNAL_SYSTEM_WINDOW, mHandler,
                Context.RECEIVER_EXPORTED);

        publishLiveState();
        // Request cached uevent snapshot from system_server LenovoPenUEventBridge.
        mHandler.postDelayed(() -> requestCachedUEventState(mContext), 250L);
    }

    public void stop() {
        if (!mStarted) {
            return;
        }
        mStarted = false;
        mHandler.removeCallbacksAndMessages(null);
        mPendingShowRunnable = null;
        dismissOverlayImmediate();
        try {
            mContext.unregisterReceiver(mUEventReceiver);
        } catch (IllegalArgumentException ignored) {
            // No-op
        }
    }

    public void onScreenOff() {
        mHandler.post(() -> {
            cancelPendingShow();
            dismissOverlayImmediate();
        });
    }

    public void onScreenOn() {
        // State stays driven purely by uevents + BLE GATT (zero sysfs polling).
    }

    public void onBtStylusConnectionChanged(boolean connected, String penName, int batteryPct,
            boolean silent) {
        mHandler.post(() -> {
            mBtConnected = connected;
            if (!TextUtils.isEmpty(penName)) {
                mBtPenName = penName;
            }
            if (batteryPct > 0 && batteryPct <= 100) {
                mBleBatteryPct = batteryPct;
                mLastValidBatteryPct = batteryPct;
                if (batteryPct > 20) {
                    cancelLowBatteryNotification();
                }
            }
            publishLiveState();

            if (silent) {
                return;
            }

            String title = resolveDisplayPenName();
            int showPct = resolveBestBatteryPct();
            if (connected) {
                String sub = (showPct > 0)
                        ? mContext.getString(R.string.stylus_popup_bt_connected_pct, showPct)
                        : mContext.getString(R.string.stylus_popup_bt_connected);
                showStylusPill(title, sub, showPct, isActivelyCharging(),
                        showPct > 0 && showPct <= 5, PILL_DURATION_MS);
                if (!mDocked && showPct > 0) {
                    checkBleLowBattery(title, showPct);
                }
            } else {
                showStylusPill(title,
                        mContext.getString(R.string.stylus_popup_bt_disconnected),
                        showPct, false, false, PILL_DURATION_MS);
            }
        });
    }

    public void onBleBatteryLevelUpdated(String penName, int batteryPct) {
        if (batteryPct <= 0 || batteryPct > 100) {
            return;
        }
        mHandler.post(() -> {
            if (!TextUtils.isEmpty(penName)) {
                mBtPenName = penName;
            }
            mBleBatteryPct = batteryPct;
            mLastValidBatteryPct = batteryPct;
            if (batteryPct > 20) {
                cancelLowBatteryNotification();
            }
            publishLiveState();
            if (!mDocked) {
                checkBleLowBattery(resolveDisplayPenName(), batteryPct);
            }
        });
    }

    private void handlePenUEventIntent(Intent intent) {
        Bundle extras = intent.getExtras();
        if (extras == null) {
            return;
        }
        String type = readStringExtra(extras, "TYPE");
        boolean isReplay = extras.getBoolean("replay", false)
                || extras.getBoolean("REPLAY", false)
                || extras.getBoolean("is_replay", false);

        if ("HALL".equalsIgnoreCase(type)) {
            boolean nowMisaligned = extras.containsKey("MISALIGNED")
                    ? extras.getBoolean("MISALIGNED", false)
                    : "ENTER".equalsIgnoreCase(readStringExtra(extras, "WRONGLOCATION"));
            boolean prevMisaligned = mMisaligned;
            mMisaligned = nowMisaligned;
            publishLiveState();
            if (!isReplay && nowMisaligned && !prevMisaligned) {
                showStylusPill(
                        resolveDisplayPenName(),
                        mContext.getString(R.string.stylus_popup_misaligned),
                        resolveBestBatteryPct(),
                        false,
                        true,
                        PILL_WARNING_DURATION_MS);
            }
            return;
        }

        if ("TP".equalsIgnoreCase(type)) {
            String touchInfo = readStringExtra(extras, "TOUCH_INFORMATION");
            if (!TextUtils.isEmpty(touchInfo) && mDockListener != null) {
                mDockListener.onTouchInformationReceived(touchInfo);
            }
            return;
        }

        if (!"QI".equalsIgnoreCase(type) && !"NFC".equalsIgnoreCase(type)) {
            return;
        }

        int attached = readIntExtra(extras, "ATTACHED", -1);
        if (attached != 0 && attached != 1) {
            return;
        }
        int level = readIntExtra(extras, "LEVEL", -1);
        String chargingState = readStringExtra(extras, "CHARGING_STATE");
        if (chargingState == null) {
            chargingState = "";
        }
        String mac = readStringExtra(extras, "MAC");

        boolean hadDockState = mHasDockState;
        boolean prevDocked = mDocked;
        boolean prevFull = mFull;
        boolean prevTempFault = mTempFault;

        boolean nowDocked = (attached == 1);
        boolean nowFull = nowDocked && "Full".equalsIgnoreCase(chargingState);
        boolean nowTempFault = nowDocked
                && ("Hot_Notcharging".equalsIgnoreCase(chargingState)
                        || "Cold_Notcharging".equalsIgnoreCase(chargingState));
        boolean nowDockLow = nowDocked && "BatteryOverLow".equalsIgnoreCase(chargingState);

        mHasDockState = true;
        mDocked = nowDocked;
        mChargingState = nowDocked ? chargingState : "";
        mFull = nowFull;
        mTempFault = nowTempFault;
        if (nowDocked) {
            mMisaligned = false;
            if (nowFull) {
                mDockBatteryPct = 100;
                mLastValidBatteryPct = 100;
            } else if (level > 0 && level <= 100) {
                mDockBatteryPct = level;
                mLastValidBatteryPct = level;
            }
            // Cancel low-battery alarm as soon as pen is docked & charging/full or > 20%.
            if ("Charging".equalsIgnoreCase(chargingState) || nowFull
                    || mDockBatteryPct > 20) {
                cancelLowBatteryNotification();
            }
        } else {
            // Detached: kernel resets LEVEL=0; NEVER clobber mLastValidBatteryPct with 0!
            mDockBatteryPct = -1;
        }

        publishLiveState();

        // Deduplicate dock listener transitions (prevents 0.8s Full Qi uevents from spamming GATT).
        boolean becameFull = nowDocked && nowFull && !prevFull;
        boolean hasNewMac = !TextUtils.isEmpty(mac) && !mac.equalsIgnoreCase(mLastReportedMac);
        if (hasNewMac) {
            mLastReportedMac = mac;
        }
        if (mDockListener != null
                && (!hadDockState || prevDocked != nowDocked || becameFull || hasNewMac)) {
            mDockListener.onWirelessDockChanged(
                    nowDocked, becameFull, chargingState, hasNewMac ? mac : null);
        }

        if (isReplay) {
            return;
        }

        String penName = resolveDisplayPenName();

        if (nowTempFault && !prevTempFault) {
            showStylusPill(
                    penName,
                    mContext.getString(R.string.stylus_popup_temp_fault),
                    resolveBestBatteryPct(),
                    false,
                    true,
                    PILL_WARNING_DURATION_MS);
            return;
        }

        if (nowDockLow && !mDockLowNotified) {
            mDockLowNotified = true;
            int pct = resolveBestBatteryPct();
            String msg = (pct > 0)
                    ? mContext.getString(R.string.stylus_popup_low_battery, pct)
                    : mContext.getString(R.string.stylus_popup_low_battery_generic);
            postLowBatteryNotification(penName, msg);
            showStylusPill(penName, msg, pct, false, true, PILL_WARNING_DURATION_MS);
            return;
        }

        if (nowDocked && !prevDocked) {
            // Fresh magnetic attach: reset once-per-attach alert guards.
            mLow20Notified = false;
            mLow5Notified = false;
            mDockLowNotified = false;

            BluetoothAdapter adapter = BluetoothAdapter.getDefaultAdapter();
            int showPct = resolveBestBatteryPct();
            if (adapter != null && !adapter.isEnabled()) {
                showStylusPill(
                        penName,
                        mContext.getString(R.string.stylus_popup_bt_off_prompt),
                        showPct,
                        isActivelyCharging(),
                        false,
                        PILL_WARNING_DURATION_MS);
            } else if (nowFull) {
                showStylusPill(
                        penName,
                        mContext.getString(R.string.stylus_popup_docked_full),
                        100,
                        false,
                        false,
                        PILL_DURATION_MS);
            } else if (showPct > 0) {
                showStylusPill(
                        penName,
                        mContext.getString(R.string.stylus_popup_docked_charging_pct, showPct),
                        showPct,
                        true,
                        false,
                        PILL_DURATION_MS);
            } else {
                showStylusPill(
                        penName,
                        mContext.getString(R.string.stylus_popup_docked_charging),
                        -1,
                        true,
                        false,
                        PILL_DURATION_MS);
            }
            return;
        }

        if (nowDocked && nowFull && !prevFull) {
            showStylusPill(
                    penName,
                    mContext.getString(R.string.stylus_popup_docked_full),
                    100,
                    false,
                    false,
                    PILL_DURATION_MS);
            return;
        }

        if (!nowDocked && prevDocked) {
            // Detached: display live BLE battery (or last valid pre-detach > 0), NEVER 0%.
            int showPct = resolveBestBatteryPct();
            String sub = (showPct > 0)
                    ? mContext.getString(R.string.stylus_popup_detached_pct, showPct)
                    : mContext.getString(R.string.stylus_popup_detached);
            showStylusPill(
                    penName,
                    sub,
                    showPct,
                    false,
                    showPct > 0 && showPct <= 5,
                    PILL_DURATION_MS);
            // Only alert if live BLE battery is strictly in 1..20% (never on 0 or stale unknown).
            if (mBleBatteryPct > 0 && mBleBatteryPct <= 20) {
                checkBleLowBattery(penName, mBleBatteryPct);
            }
        }
    }

    private void checkBleLowBattery(String penName, int level) {
        // Strictly require valid 1..20% BLE reading — NEVER alert on 0%.
        if (!isPopupEnabled() || mDocked || level < 1 || level > 20) {
            return;
        }
        if (level <= 5 && !mLow5Notified) {
            mLow5Notified = true;
            mLow20Notified = true;
            String msg = mContext.getString(R.string.stylus_popup_low_battery_critical, level);
            postLowBatteryNotification(penName, msg);
            showStylusPill(penName, msg, level, false, true, PILL_WARNING_DURATION_MS);
        } else if (level <= 20 && !mLow20Notified) {
            mLow20Notified = true;
            String msg = mContext.getString(R.string.stylus_popup_low_battery, level);
            postLowBatteryNotification(penName, msg);
            showStylusPill(penName, msg, level, false, true, PILL_WARNING_DURATION_MS);
        }
    }

    private boolean isActivelyCharging() {
        return mDocked && !mFull && !mTempFault
                && "Charging".equalsIgnoreCase(mChargingState);
    }

    private int resolveBestBatteryPct() {
        if (mDocked && mDockBatteryPct > 0) {
            return mDockBatteryPct;
        }
        if (mBleBatteryPct > 0) {
            return mBleBatteryPct;
        }
        if (mLastValidBatteryPct > 0) {
            return mLastValidBatteryPct;
        }
        return -1;
    }

    private void publishLiveState() {
        StylusLiveState snap = new StylusLiveState(
                mBtConnected,
                mBtPenName,
                mBleBatteryPct,
                mDocked,
                mChargingState,
                mDockBatteryPct,
                mMisaligned,
                mPenWritingActive);
        sLatestState = snap;
        for (LiveStateListener listener : sStateListeners) {
            try {
                listener.onStylusLiveStateChanged(snap);
            } catch (RuntimeException e) {
                Log.w(TAG, "Stylus LiveStateListener error", e);
            }
        }
    }

    private void ensureNotificationChannel() {
        if (mNotificationManager == null) {
            return;
        }
        NotificationChannel ch = new NotificationChannel(
                CHANNEL_LOW_BATTERY,
                mContext.getString(R.string.stylus_low_battery_channel),
                NotificationManager.IMPORTANCE_HIGH);
        ch.setDescription(mContext.getString(R.string.stylus_popup_summary));
        mNotificationManager.createNotificationChannel(ch);
    }

    private void postLowBatteryNotification(String title, String text) {
        if (mNotificationManager == null) {
            return;
        }
        Intent launch = new Intent(mContext, StylusSettingsActivity.class);
        launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP);
        PendingIntent pi = PendingIntent.getActivity(
                mContext, 0, launch,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        Notification notif = new Notification.Builder(mContext, CHANNEL_LOW_BATTERY)
                .setSmallIcon(R.drawable.ic_settings_stylus)
                .setContentTitle(title)
                .setContentText(text)
                .setAutoCancel(true)
                .setContentIntent(pi)
                .build();
        try {
            mNotificationManager.notify(NOTIF_ID_LOW_BATTERY, notif);
        } catch (RuntimeException e) {
            Log.w(TAG, "Unable to post low-battery stylus notification", e);
        }
    }

    private void cancelLowBatteryNotification() {
        if (mNotificationManager == null) {
            return;
        }
        try {
            mNotificationManager.cancel(NOTIF_ID_LOW_BATTERY);
        } catch (RuntimeException ignored) {
            // No-op
        }
    }

    private void cancelPendingShow() {
        if (mPendingShowRunnable != null) {
            mHandler.removeCallbacks(mPendingShowRunnable);
            mPendingShowRunnable = null;
        }
    }

    private void showStylusPill(String title, String subtitle, int batteryPct,
            boolean charging, boolean warning, long durationMs) {
        if (!isPopupEnabled() || mWindowManager == null) {
            return;
        }
        if (mPowerManager != null && !mPowerManager.isInteractive()) {
            return;
        }
        // Coalesce rapid updates so at most ONE show runnable is ever queued.
        cancelPendingShow();
        mPendingShowRunnable = () -> {
            mPendingShowRunnable = null;
            showStylusPillOnMain(title, subtitle, batteryPct, charging, warning, durationMs);
        };
        mHandler.post(mPendingShowRunnable);
    }

    private void showStylusPillOnMain(String title, String subtitle, int batteryPct,
            boolean charging, boolean warning, long durationMs) {
        dismissOverlayImmediate();

        boolean night = (mContext.getResources().getConfiguration().uiMode
                & Configuration.UI_MODE_NIGHT_MASK) == Configuration.UI_MODE_NIGHT_YES;
        int bgColor = night ? 0xF221242B : 0xF5FFFFFF;
        int borderColor = warning
                ? 0xFFE53935
                : (night ? 0x33FFFFFF : 0x22000000);
        int titleColor = night ? 0xFFF5F7FA : 0xFF1A1C1E;
        int subColor = warning
                ? (night ? 0xFFFF8A80 : 0xFFD32F2F)
                : (night ? 0xFFB8C0CC : 0xFF5F6368);
        int accentColor = warning ? 0xFFE53935 : (night ? 0xFF8AB4F8 : 0xFF1A73E8);

        LinearLayout pill = new LinearLayout(mContext);
        pill.setOrientation(LinearLayout.HORIZONTAL);
        pill.setGravity(Gravity.CENTER_VERTICAL);
        int padH = dp(18);
        int padV = dp(11);
        pill.setPadding(padH, padV, padH, padV);
        pill.setElevation(dp(8));

        GradientDrawable bg = new GradientDrawable();
        bg.setShape(GradientDrawable.RECTANGLE);
        bg.setCornerRadius(dp(28));
        bg.setColor(bgColor);
        bg.setStroke(dp(1), borderColor);
        pill.setBackground(bg);

        ImageView icon = new ImageView(mContext);
        icon.setImageResource(R.drawable.ic_settings_stylus);
        icon.setColorFilter(accentColor);
        LinearLayout.LayoutParams iconLp = new LinearLayout.LayoutParams(dp(24), dp(24));
        iconLp.setMarginEnd(dp(12));
        pill.addView(icon, iconLp);

        LinearLayout textCol = new LinearLayout(mContext);
        textCol.setOrientation(LinearLayout.VERTICAL);

        TextView titleView = new TextView(mContext);
        titleView.setText(title);
        titleView.setTextColor(titleColor);
        titleView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f);
        titleView.setTypeface(Typeface.DEFAULT_BOLD);
        titleView.setMaxLines(1);
        titleView.setEllipsize(TextUtils.TruncateAt.END);
        textCol.addView(titleView);

        TextView subView = new TextView(mContext);
        subView.setText(subtitle);
        subView.setTextColor(subColor);
        subView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        subView.setMaxLines(2);
        subView.setEllipsize(TextUtils.TruncateAt.END);
        textCol.addView(subView);

        LinearLayout.LayoutParams textLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        textLp.setMarginEnd(batteryPct > 0 ? dp(14) : 0);
        pill.addView(textCol, textLp);

        if (batteryPct > 0) {
            pill.addView(buildBatteryBadge(batteryPct, charging, warning, night));
        }

        int topOffset = getStatusBarHeight() + dp(14);
        Display display = mWindowManager.getDefaultDisplay();
        if (display != null) {
            int rot = display.getRotation();
            if (rot == android.view.Surface.ROTATION_90
                    || rot == android.view.Surface.ROTATION_270) {
                topOffset += dp(4);
            }
        }

        // FLAG_NOT_TOUCHABLE guarantees the floating pill NEVER blocks touch or stylus input.
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                        | WindowManager.LayoutParams.FLAG_SHOW_WHEN_LOCKED,
                PixelFormat.TRANSLUCENT);
        lp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
        lp.y = topOffset;
        lp.setTitle("LenovoStylusPopup");

        pill.setAlpha(0f);
        pill.setTranslationY(-dp(24));
        try {
            mWindowManager.addView(pill, lp);
            mOverlayView = pill;
            mOverlayAdded = true;
            pill.animate()
                    .alpha(1f)
                    .translationY(0f)
                    .setDuration(220L)
                    .start();
            mHandler.removeCallbacks(mDismissRunnable);
            mHandler.postDelayed(mDismissRunnable, durationMs);
        } catch (RuntimeException e) {
            Log.w(TAG, "Unable to display stylus floating pill", e);
            mOverlayView = null;
            mOverlayAdded = false;
        }
    }

    /** 6-band horizontal battery indicator matching stock PenNotification levels. */
    private View buildBatteryBadge(int pct, boolean charging, boolean warning, boolean night) {
        int clamped = Math.max(1, Math.min(100, pct));
        int fillColor;
        if (warning || clamped <= 5) {
            fillColor = 0xFFE53935;
        } else if (clamped <= 20) {
            fillColor = 0xFFFB8C00;
        } else if (charging) {
            fillColor = 0xFF34A853;
        } else {
            fillColor = night ? 0xFF8AB4F8 : 0xFF1A73E8;
        }

        int bandRatio;
        if (clamped >= 96) {
            bandRatio = 100;
        } else if (clamped >= 66) {
            bandRatio = 80;
        } else if (clamped >= 36) {
            bandRatio = 60;
        } else if (clamped >= 21) {
            bandRatio = 40;
        } else if (clamped >= 6) {
            bandRatio = 22;
        } else {
            bandRatio = 10;
        }

        LinearLayout row = new LinearLayout(mContext);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);

        int shellW = dp(30);
        int shellH = dp(14);
        LinearLayout shell = new LinearLayout(mContext);
        shell.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        shell.setPadding(dp(2), dp(2), dp(2), dp(2));
        GradientDrawable shellBg = new GradientDrawable();
        shellBg.setShape(GradientDrawable.RECTANGLE);
        shellBg.setCornerRadius(dp(4));
        shellBg.setColor(Color.TRANSPARENT);
        shellBg.setStroke(dp(1), night ? 0x99FFFFFF : 0x88000000);
        shell.setBackground(shellBg);

        View fill = new View(mContext);
        GradientDrawable fillBg = new GradientDrawable();
        fillBg.setShape(GradientDrawable.RECTANGLE);
        fillBg.setCornerRadius(dp(2));
        fillBg.setColor(fillColor);
        fill.setBackground(fillBg);
        int fillW = Math.max(dp(3), ((shellW - dp(4)) * bandRatio) / 100);
        shell.addView(fill, new LinearLayout.LayoutParams(fillW, shellH - dp(4)));

        row.addView(shell, new LinearLayout.LayoutParams(shellW, shellH));

        TextView label = new TextView(mContext);
        label.setText((charging ? "\u26A1 " : "") + clamped + "%");
        label.setTextColor(warning || clamped <= 5
                ? (night ? 0xFFFF8A80 : 0xFFD32F2F)
                : (night ? 0xFFF5F7FA : 0xFF1A1C1E));
        label.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        label.setTypeface(Typeface.DEFAULT_BOLD);
        LinearLayout.LayoutParams labelLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        labelLp.setMarginStart(dp(6));
        row.addView(label, labelLp);

        return row;
    }

    /**
     * Unconditionally removes any added overlay view — NEVER gated on
     * {@code isAttachedToWindow()}, which previously leaked windows when a second pill arrived
     * before the first finished ViewRootImpl traversal.
     */
    private void dismissOverlayImmediate() {
        mHandler.removeCallbacks(mDismissRunnable);
        View view = mOverlayView;
        boolean wasAdded = mOverlayAdded;
        mOverlayView = null;
        mOverlayAdded = false;
        if (view != null && wasAdded && mWindowManager != null) {
            try {
                mWindowManager.removeViewImmediate(view);
            } catch (RuntimeException e) {
                Log.w(TAG, "Unable to remove stylus floating pill", e);
            }
        }
    }

    private String resolveDisplayPenName() {
        if (!TextUtils.isEmpty(mBtPenName)) {
            return mBtPenName;
        }
        String type = mPrefs.getString(
                PenUtilsService.STYLUS_PEN_TYPE_KEY, PenUtilsService.PEN_TYPE_PRO_2);
        if (PenUtilsService.PEN_TYPE_PRO.equals(type)) {
            return mContext.getString(R.string.stylus_pen_type_pro);
        }
        if (PenUtilsService.PEN_TYPE_PLUS.equals(type)) {
            return mContext.getString(R.string.stylus_pen_type_plus);
        }
        if (PenUtilsService.PEN_TYPE_PRECISION_3.equals(type)) {
            return mContext.getString(R.string.stylus_pen_type_precision_3);
        }
        return mContext.getString(R.string.stylus_pen_type_pro_2);
    }

    private static String readStringExtra(Bundle extras, String key) {
        Object val = extras.get(key);
        return val != null ? String.valueOf(val).trim() : null;
    }

    private static int readIntExtra(Bundle extras, String key, int defVal) {
        Object val = extras.get(key);
        if (val instanceof Number) {
            return ((Number) val).intValue();
        }
        if (val instanceof String) {
            try {
                return Integer.parseInt(((String) val).trim());
            } catch (NumberFormatException ignored) {
                return defVal;
            }
        }
        return defVal;
    }

    private int getStatusBarHeight() {
        int resId = mContext.getResources().getIdentifier(
                "status_bar_height", "dimen", "android");
        return resId > 0 ? mContext.getResources().getDimensionPixelSize(resId) : dp(28);
    }

    private int dp(int value) {
        return Math.round(value * mContext.getResources().getDisplayMetrics().density);
    }
}
