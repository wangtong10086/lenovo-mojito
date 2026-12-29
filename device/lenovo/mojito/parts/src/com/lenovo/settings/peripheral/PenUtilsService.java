/*
 * SPDX-FileCopyrightText: 2024 Paranoid Android
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.peripheral;

import android.app.ActivityManager;
import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.content.SharedPreferences.OnSharedPreferenceChangeListener;
import android.database.ContentObserver;
import android.graphics.PixelFormat;
import android.hardware.input.InputManager;
import android.hardware.input.InputManager.InputDeviceListener;
import android.os.Handler;
import android.os.IBinder;
import android.os.PowerManager;
import android.os.UserHandle;
import android.provider.Settings;
import android.util.Log;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.View;
import android.view.WindowManager;

import androidx.preference.PreferenceManager;

import com.android.internal.os.BackgroundThread;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;

/**
 * Manages TB522FU Novatek NT36536E TDDI active stylus mode, 1:1 stock {@code supportPen}
 * refresh-rate &amp; {@code /proc/HighReportRate} coordination, screen-OFF tap-to-wake,
 * persistent BLE GATT control ({@link PenBleGattController}), kernel uevent-bridged floating
 * status popups ({@link StylusPopupController}), and Pogo keyboard ({@code 17EF:62DA}) state
 * restoration.
 *
 * <p>Hardware invariants verified against stock ZUXOS 2.5.10.076 disassembly:
 * <ul>
 *   <li>NT36536E TDDI physically requires display refresh rate {@code <= 120 Hz} AND
 *       {@code /proc/HighReportRate = 0} ({@code [0x76, 0x00]}) to scan the active stylus.
 *       When the pen is writing/active ({@code stylus_available_state = 1}), {@code DisplayModeDirector}
 *       caps refresh rate to {@code <= 120 Hz} and this service writes {@code /proc/HighReportRate = 0}.
 *       When docked/inactive ({@code stylus_available_state = 0}), {@code 144 Hz} and
 *       {@code /proc/HighReportRate = 1} are restored seamlessly.</li>
 *   <li>{@code /proc/support_pen}: {@code 0->OFF, 1->ON, 2->OFF (unpaired MAC discovery!),
 *       3->ON (BT paired active)}. This service writes {@code 1} or {@code 3} — NEVER {@code 2}.</li>
 *   <li>{@code /proc/pen_wakeup_mode} ({@code [0x7D, 0x01]}): screen-OFF quick-note ONLY; never
 *       written to {@code 1} while the display is ON.</li>
 * </ul>
 */
public class PenUtilsService extends Service {

    private static final String TAG = "LenovoPartsPenUtils";

    public static final String STYLUS_KEY = "stylus_switch_key";
    public static final String STYLUS_PEN_TYPE_KEY = "stylus_pen_type_key";
    public static final String STYLUS_WAKEUP_KEY = "stylus_wakeup_key";
    public static final String STYLUS_REFRESH_RATE_KEY = "stylus_refresh_rate_key";
    public static final String STYLUS_AVAILABLE_STATE_KEY = "stylus_available_state";
    private static final String PREF_MIGRATED_V3 = "stylus_pref_migrated_v3";

    // Stock ZUXOS 2.5.10.076 BluetoothPenUtils.transPenType() values for /proc/pen_type:
    //   1 = Precision Pen 3, 2 = Tab Pen Plus (617F), 5 = Tab Pen Pro (61A1),
    //   6 = Tab Pen Pro 2 (622E)
    public static final String PEN_TYPE_PRO_2 = "6";
    public static final String PEN_TYPE_PRO = "5";
    public static final String PEN_TYPE_PLUS = "2";
    public static final String PEN_TYPE_PRECISION_3 = "1";

    public static final String PEN_REFRESH_RATE_AUTO = "auto";
    public static final String PEN_REFRESH_RATE_120 = "120";
    public static final String PEN_REFRESH_RATE_60 = "60";
    public static final String PEN_REFRESH_RATE_OFF = "off";

    private static final String PEN_MODE_NODE = "/proc/support_pen";
    private static final String PEN_TYPE_NODE = "/proc/pen_type";
    private static final String PEN_WAKEUP_SWITCH_NODE = "/proc/pen_wakeup_switch";
    private static final String PEN_WAKEUP_MODE_NODE = "/proc/pen_wakeup_mode";
    private static final String PEN_HIGH_REPORT_RATE_NODE = "/proc/HighReportRate";

    // Wait 500 ms after ACTION_SCREEN_ON so nvt_ts_resume wakes SPI before /proc/* writes.
    private static final long SCREEN_ON_PROCFS_DELAY_MS = 500L;
    private static final int REFRESH_RATE_RETRY_DELAY_MS = 1000;
    private static final int REFRESH_RATE_MAX_RETRIES = 5;

    private boolean mIsPenModeForced;
    private boolean mIsPenConnected;
    private boolean mHasDockState;
    private boolean mIsWirelessDocked;
    private boolean mPenStillAsleep;
    private boolean mSixtyHzConstraintActive;
    private boolean mWasPogoConnected;
    private int mCurrentUserId;
    private int mRefreshRateRetryCount;
    private String mLastAppliedPenType = "";
    private int mLastAppliedSupportPen = -1;
    // Only mReportHandler accesses the cached hardware mode. Serializing
    // writes keeps the latest dock/pen choice last even during a restore.
    private final Handler mReportHandler = new Handler(BackgroundThread.get().getLooper());
    private int mLastAppliedHighReportRate = -1;
    private int mLastAppliedWakeupSwitch = -1;
    private int mLastAppliedWakeupMode = -1;
    private int mLastAppliedStylusAvail = -1;

    private InputManager mInputManager;
    private PowerManager mPowerManager;
    private SharedPreferences mSharedPrefs;
    private Handler mHandler;
    private WindowManager mWindowManager;
    private View mRefreshRateWindow;
    private boolean mRefreshRateWindowAdded;
    private PenBleGattController mBleGattController;
    private PenHapticController mHapticController;
    private StylusPopupController mPopupController;
    private ContentObserver mStylusAvailObserver;

    private final Runnable mScreenOnProcfsRunnable = () -> {
        if (!mPowerManager.isInteractive()) return;
        mLastAppliedPenType = "";
        mLastAppliedSupportPen = -1;
        mLastAppliedWakeupSwitch = -1;
        mLastAppliedWakeupMode = -1;
        // Screen is ON: ensure /proc/pen_wakeup_mode is 0 (screen-OFF quick-note only!).
        applyPenWakeupNodes(/* screenOn= */ true);
        refreshPenMode(/* afterResume= */ true);
        KeyboardController.restoreAll(PenUtilsService.this);
    };

    private final BroadcastReceiver mSystemEventReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            if (intent == null || intent.getAction() == null) {
                return;
            }
            switch (intent.getAction()) {
                case Intent.ACTION_USER_SWITCHED:
                    switchUser(intent.getIntExtra(
                            Intent.EXTRA_USER_HANDLE, ActivityManager.getCurrentUser()));
                    break;
                case Intent.ACTION_SCREEN_ON:
                    // A second power press may arrive before the delayed resume work.
                    mLastAppliedWakeupSwitch = -1;
                    mLastAppliedWakeupMode = -1;
                    if (mBleGattController != null) {
                        mBleGattController.onScreenOn();
                    }
                    if (mHapticController != null) {
                        mHapticController.onScreenOn();
                    }
                    if (mPopupController != null) {
                        mPopupController.onScreenOn();
                    }
                    // Delay /proc/* writes 500 ms so nvt_ts_resume wakes SPI cleanly first.
                    mHandler.removeCallbacks(mScreenOnProcfsRunnable);
                    mHandler.postDelayed(mScreenOnProcfsRunnable, SCREEN_ON_PROCFS_DELAY_MS);
                    break;
                case Intent.ACTION_SCREEN_OFF:
                    mHandler.removeCallbacks(mScreenOnProcfsRunnable);
                    mReportHandler.removeCallbacksAndMessages(null);
                    // Only enable /proc/pen_wakeup_mode=1 on screen OFF (stock quick-note policy).
                    applyPenWakeupNodes(/* screenOn= */ false);
                    if (mHapticController != null) {
                        mHapticController.onScreenOff();
                    }
                    if (mBleGattController != null) {
                        mBleGattController.onScreenOff();
                    }
                    if (mPopupController != null) {
                        mPopupController.onScreenOff();
                    }
                    break;
                default:
                    break;
            }
        }
    };

    @Override
    public void onCreate() {
        super.onCreate();
        mCurrentUserId = ActivityManager.getCurrentUser();
        mHandler = new Handler(getMainLooper());
        mInputManager = getSystemService(InputManager.class);
        mPowerManager = getSystemService(PowerManager.class);
        mInputManager.registerInputDeviceListener(mInputDeviceListener, null);
        mSharedPrefs = PreferenceManager.getDefaultSharedPreferences(this);
        migratePreferencesV3();
        mSharedPrefs.registerOnSharedPreferenceChangeListener(mSharedPrefsListener);
        // Default active Novatek stylus mode ON out-of-box so Tab Pen Pro 2 draws immediately.
        mIsPenModeForced = mSharedPrefs.getBoolean(STYLUS_KEY, true);
        mWasPogoConnected = KeyboardController.isPogoKeyboardConnected(this);
        mWindowManager = getSystemService(WindowManager.class);

        IntentFilter filter = new IntentFilter();
        filter.addAction(Intent.ACTION_USER_SWITCHED);
        filter.addAction(Intent.ACTION_SCREEN_ON);
        filter.addAction(Intent.ACTION_SCREEN_OFF);
        registerReceiverAsUser(mSystemEventReceiver, UserHandle.ALL, filter, null, mHandler);

        mStylusAvailObserver = new ContentObserver(mHandler) {
            @Override
            public void onChange(boolean selfChange) {
                syncFromExternalStylusAvailableState();
            }
        };
        getContentResolver().registerContentObserver(
                Settings.System.getUriFor(STYLUS_AVAILABLE_STATE_KEY),
                false,
                mStylusAvailObserver,
                UserHandle.USER_ALL);

        mPopupController = new StylusPopupController(
                this, new StylusPopupController.DockEventListener() {
            @Override
            public void onWirelessDockChanged(boolean docked, boolean becameFull,
                    String chargingState, String mac) {
                boolean prevDocked = mIsWirelessDocked;
                boolean hadDock = mHasDockState;
                mHasDockState = true;
                mIsWirelessDocked = docked;
                if (!docked) {
                    // Lifting off magnetic dock always wakes pen from still-sleep immediately.
                    mPenStillAsleep = false;
                }
                if (mBleGattController != null) {
                    mBleGattController.setWirelessDocked(docked);
                    if (mac != null && !mac.isEmpty()) {
                        mBleGattController.onLearnedPenMac(mac);
                    }
                    if (!docked && prevDocked) {
                        mBleGattController.onMagneticDetach();
                    } else if (becameFull) {
                        // Strictly deduplicated on !prevFull transition (fixes 0.8s Full spam).
                        mBleGattController.onDockFull();
                    }
                }
                if (!hadDock || prevDocked != docked) {
                    Log.i(TAG, "Wireless dock state updated: docked=" + docked
                            + " charging=" + chargingState);
                    refreshPenMode();
                }
            }

            @Override
            public void onTouchInformationReceived(String touchInfoHex) {
                if (mHapticController != null) {
                    mHapticController.onTouchInformationReceived(touchInfoHex);
                }
            }
        });

        mBleGattController = new PenBleGattController(this, new PenBleGattController.Listener() {
            @Override
            public void onBtStylusConnectionChanged(boolean connected, String penName,
                    int batteryPct, boolean silent) {
                if (connected) {
                    mPenStillAsleep = false;
                }
                if (mPopupController != null) {
                    mPopupController.onBtStylusConnectionChanged(
                            connected, penName, batteryPct, silent);
                }
                refreshPenMode();
            }

            @Override
            public void onBleBatteryLevelUpdated(String penName, int batteryPct) {
                if (mPopupController != null) {
                    mPopupController.onBleBatteryLevelUpdated(penName, batteryPct);
                }
            }

            @Override
            public void onPenMotionChanged(boolean moving) {
                boolean nowStill = !moving;
                if (mPenStillAsleep != nowStill) {
                    Log.i(TAG, "GATT pen motion state changed: moving=" + moving);
                    mPenStillAsleep = nowStill;
                    refreshPenMode();
                }
            }

            @Override
            public void onHapticGattReadyChanged(boolean ready) {
                if (mHapticController != null) {
                    mHapticController.onHapticGattReadyChanged(ready);
                }
            }
        });

        mHapticController = new PenHapticController(this, mBleGattController);

        mPopupController.start();
        mHapticController.start();
        mBleGattController.start();

        boolean screenOn = (mPowerManager == null) || mPowerManager.isInteractive();
        applyPenWakeupNodes(screenOn);
        refreshPenMode();
        KeyboardController.restoreAll(this);
    }

    /**
     * One-time v3 migration: switches prior "off" default to "auto" (<=120 Hz + HighReportRate=0
     * while writing/detached, 144 Hz + HighReportRate=1 when docked) and clears the retired
     * stylus_high_report_rate_key toggle.
     */
    private void migratePreferencesV3() {
        if (mSharedPrefs.getBoolean(PREF_MIGRATED_V3, false)) {
            return;
        }
        Log.i(TAG, "Applying v3 stylus migration (active=true, refreshMode=auto)");
        mSharedPrefs.edit()
                .putBoolean(STYLUS_KEY, true)
                .putString(STYLUS_REFRESH_RATE_KEY, PEN_REFRESH_RATE_AUTO)
                .remove("stylus_high_report_rate_key")
                .putBoolean(PREF_MIGRATED_V3, true)
                .apply();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        updateForegroundUser();
        boolean screenOn = (mPowerManager == null) || mPowerManager.isInteractive();
        applyPenWakeupNodes(screenOn);
        refreshPenMode();
        KeyboardController.restoreAll(this);
        return START_STICKY;
    }

    @Override
    public void onDestroy() {
        mHandler.removeCallbacksAndMessages(null);
        mReportHandler.removeCallbacksAndMessages(null);
        if (mStylusAvailObserver != null) {
            getContentResolver().unregisterContentObserver(mStylusAvailObserver);
            mStylusAvailObserver = null;
        }
        if (mHapticController != null) {
            mHapticController.stop();
            mHapticController = null;
        }
        if (mBleGattController != null) {
            mBleGattController.stop();
            mBleGattController = null;
        }
        if (mPopupController != null) {
            mPopupController.stop();
            mPopupController = null;
        }
        removeSixtyHzConstraint();
        mInputManager.unregisterInputDeviceListener(mInputDeviceListener);
        mSharedPrefs.unregisterOnSharedPreferenceChangeListener(mSharedPrefsListener);
        unregisterReceiver(mSystemEventReceiver);
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    private void switchUser(int userId) {
        if (userId == mCurrentUserId) {
            return;
        }
        mCurrentUserId = userId;
        mLastAppliedStylusAvail = -1;
        refreshPenMode();
    }

    private void updateForegroundUser() {
        int userId = ActivityManager.getCurrentUser();
        if (userId != mCurrentUserId) {
            switchUser(userId);
        }
    }

    private static boolean writeNode(String path, String value) {
        File file = new File(path);
        if (!file.exists() || !file.canWrite()) {
            Log.w(TAG, "Cannot write '" + value + "' to " + path
                    + " (exists=" + file.exists() + ", canWrite=" + file.canWrite() + ")");
            return false;
        }
        try (FileOutputStream fos = new FileOutputStream(file)) {
            fos.write(value.getBytes(StandardCharsets.US_ASCII));
            fos.flush();
            return true;
        } catch (IOException | SecurityException e) {
            Log.w(TAG, "Failed writing '" + value + "' to " + path, e);
            return false;
        }
    }

    /**
     * Stock policy: {@code /proc/pen_wakeup_switch} follows user pref; {@code /proc/pen_wakeup_mode}
     * ({@code [0x7D, 0x01]}) is strictly screen-OFF quick-note ONLY and must stay {@code 0} while
     * the display is ON.
     */
    private void applyPenWakeupNodes(boolean screenOn) {
        boolean wakeupEnabled = mSharedPrefs.getBoolean(STYLUS_WAKEUP_KEY, true);
        int wakeupSwitch = wakeupEnabled ? 1 : 0;
        if (wakeupSwitch != mLastAppliedWakeupSwitch
                && writeNode(PEN_WAKEUP_SWITCH_NODE, Integer.toString(wakeupSwitch))) {
            mLastAppliedWakeupSwitch = wakeupSwitch;
        }
        boolean quickNoteActive = !screenOn && wakeupEnabled && mIsPenModeForced
                && !mIsWirelessDocked;
        int mode = quickNoteActive ? 1 : 0;
        // A redundant 0x7D command races TDDI suspend and blocks this broadcast
        // on the SPI lock. Resume invalidates both caches after firmware reload.
        if (mode != mLastAppliedWakeupMode
                && writeNode(PEN_WAKEUP_MODE_NODE, Integer.toString(mode))) {
            mLastAppliedWakeupMode = mode;
        }
    }

    private void applyHighReportRate(int desiredValue, boolean afterResume) {
        mReportHandler.post(() -> {
            if (afterResume) {
                mLastAppliedHighReportRate = -1;
                if (!mPowerManager.isInteractive()) return;
                // Stock nvt_restore_cmd_func sometimes times out on 0x76
                // while still caching 1. Repeating 1 updates the proc log
                // only. Go through normal pen scan after firmware settles
                // so the driver actually sends 0x76 01 to the controller.
                // Never enable high report rate as part of pen-mode restore.
                if (desiredValue == 1) writeHighReportRate(0);
            }
            writeHighReportRate(desiredValue);
        });
    }

    private void writeHighReportRate(int desiredValue) {
        if (mLastAppliedHighReportRate == desiredValue) {
            return;
        }
        Log.i(TAG, "Setting /proc/HighReportRate=" + desiredValue
                + (desiredValue == 0 ? " (TDDI pen scan enabled)" : " (144Hz non-pen mode)"));
        if (writeNode(PEN_HIGH_REPORT_RATE_NODE, Integer.toString(desiredValue))) {
            mLastAppliedHighReportRate = desiredValue;
        }
    }

    private void applyStylusAvailableState(boolean penWritingActive, boolean afterResume) {
        int desired = penWritingActive ? 1 : 0;
        // 1:1 stock DisplayModeDirector.supportPen(boolean):
        //   penWritingActive=true  -> stylus_available_state=1 (<=120 Hz) + /proc/HighReportRate=0
        //   penWritingActive=false -> stylus_available_state=0 (144 Hz)   + /proc/HighReportRate=1
        if (mLastAppliedStylusAvail != desired) {
            try {
                ContentResolver cr = getContentResolver();
                if (Settings.System.putIntForUser(cr, STYLUS_AVAILABLE_STATE_KEY, desired,
                        ActivityManager.getCurrentUser())) {
                    mLastAppliedStylusAvail = desired;
                    Log.i(TAG, "supportPen(" + penWritingActive + "): stylus_available_state="
                            + desired);
                } else {
                    Log.w(TAG, "Unable to write Settings.System." + STYLUS_AVAILABLE_STATE_KEY);
                }
            } catch (RuntimeException e) {
                Log.w(TAG, "Unable to write Settings.System." + STYLUS_AVAILABLE_STATE_KEY, e);
            }
        }
        applyHighReportRate(penWritingActive ? 0 : 1, afterResume);
        if (mBleGattController != null) {
            mBleGattController.setWritingConnectionPriority(penWritingActive);
        }
        if (mHapticController != null) {
            mHapticController.onPenWritingActiveChanged(penWritingActive);
        }
        if (mPopupController != null) {
            mPopupController.setPenWritingActive(penWritingActive);
        }
    }

    private void syncFromExternalStylusAvailableState() {
        int val;
        try {
            val = Settings.System.getIntForUser(
                    getContentResolver(), STYLUS_AVAILABLE_STATE_KEY, 0,
                    ActivityManager.getCurrentUser());
        } catch (RuntimeException e) {
            return;
        }
        int normalized = (val == 1) ? 1 : 0;
        if (normalized == mLastAppliedStylusAvail) {
            return;
        }
        mLastAppliedStylusAvail = normalized;
        boolean penActive = (normalized == 1);
        Log.i(TAG, "External stylus_available_state=" + normalized
                + " -> syncing /proc/HighReportRate=" + (penActive ? 0 : 1));
        applyHighReportRate(penActive ? 0 : 1, /* afterResume= */ false);
        if (mBleGattController != null) {
            mBleGattController.setWritingConnectionPriority(penActive);
        }
        if (mHapticController != null) {
            mHapticController.onPenWritingActiveChanged(penActive);
        }
        if (mPopupController != null) {
            mPopupController.setPenWritingActive(penActive);
        }
    }

    private String resolvePenType(InputDevice connectedBtPen) {
        if (connectedBtPen != null) {
            int pid = connectedBtPen.getProductId();
            if (pid == PenButtonActions.PEN_PRO_2_PRODUCT_ID) {
                return PEN_TYPE_PRO_2;
            }
            if (pid == PenButtonActions.PEN_PRO_PRODUCT_ID) {
                return PEN_TYPE_PRO;
            }
            if (pid == PenButtonActions.PEN_PLUS_PRODUCT_ID) {
                return PEN_TYPE_PLUS;
            }
        }
        String pref = mSharedPrefs.getString(STYLUS_PEN_TYPE_KEY, PEN_TYPE_PRO_2);
        if (PEN_TYPE_PRO_2.equals(pref) || PEN_TYPE_PRO.equals(pref)
                || PEN_TYPE_PLUS.equals(pref) || PEN_TYPE_PRECISION_3.equals(pref)) {
            return pref;
        }
        return PEN_TYPE_PRO_2;
    }

    private String getRefreshRateMode() {
        String mode = mSharedPrefs.getString(STYLUS_REFRESH_RATE_KEY, PEN_REFRESH_RATE_AUTO);
        if (PEN_REFRESH_RATE_AUTO.equals(mode) || PEN_REFRESH_RATE_120.equals(mode)
                || PEN_REFRESH_RATE_60.equals(mode) || PEN_REFRESH_RATE_OFF.equals(mode)) {
            return mode;
        }
        return PEN_REFRESH_RATE_AUTO;
    }

    /**
     * Computes whether NT36536E TDDI active stylus scanning ({@code <= 120 Hz} +
     * {@code /proc/HighReportRate = 0}) should be active right now.
     */
    private boolean computePenWritingActive(String mode, boolean btConnected) {
        if (!mIsPenModeForced || PEN_REFRESH_RATE_OFF.equals(mode)) {
            return false;
        }
        if (PEN_REFRESH_RATE_120.equals(mode) || PEN_REFRESH_RATE_60.equals(mode)) {
            return true;
        }
        // "auto" (default): active when pen is detached/in-hand & awake; docked -> 144 Hz!
        if (mHasDockState) {
            if (mIsWirelessDocked) {
                return false;
            }
            return !mPenStillAsleep;
        }
        // Dock state not yet reported by bridge: active if BT pen is connected and awake.
        return btConnected && !mPenStillAsleep;
    }

    private void refreshPenMode() {
        refreshPenMode(/* afterResume= */ false);
    }

    private void refreshPenMode(boolean afterResume) {
        InputDevice connectedBtPen = null;
        for (int id : mInputManager.getInputDeviceIds()) {
            InputDevice device = mInputManager.getInputDevice(id);
            if (PenButtonActions.isLenovoPen(device)) {
                connectedBtPen = device;
                break;
            }
        }

        boolean btConnected = (connectedBtPen != null)
                || (mBleGattController != null && mBleGattController.isBtStylusConnected());
        mIsPenConnected = btConnected;
        boolean wirelessDocked = mIsWirelessDocked
                || (mPopupController != null && mPopupController.isWirelessDocked());
        boolean penModeEnabled = mIsPenModeForced || btConnected || wirelessDocked;

        if (penModeEnabled) {
            String penType = resolvePenType(connectedBtPen);
            if (!penType.equals(mLastAppliedPenType)) {
                Log.i(TAG, "Setting /proc/pen_type=" + penType);
                if (writeNode(PEN_TYPE_NODE, penType)) {
                    mLastAppliedPenType = penType;
                }
            }
            // Stock nvt_36xxx.ko mapping: 1=ON (enabled), 3=ON (BT HID connected).
            // NEVER write 2 (unpaired BLE MAC discovery; nvt_restore_cmd_func maps 2->0 OFF!).
            int desiredSupport = btConnected ? 3 : 1;
            if (mLastAppliedSupportPen != desiredSupport) {
                if (desiredSupport == 3 && mLastAppliedSupportPen != 1) {
                    writeNode(PEN_MODE_NODE, "1");
                }
                Log.i(TAG, "Setting /proc/support_pen=" + desiredSupport);
                if (writeNode(PEN_MODE_NODE, Integer.toString(desiredSupport))) {
                    mLastAppliedSupportPen = desiredSupport;
                }
            }
        } else {
            if (mLastAppliedSupportPen != 0) {
                Log.i(TAG, "Setting /proc/support_pen=0");
                if (writeNode(PEN_MODE_NODE, "0")) {
                    mLastAppliedSupportPen = 0;
                }
            }
        }

        String refreshMode = getRefreshRateMode();
        boolean penWritingActive = computePenWritingActive(refreshMode, btConnected);
        applyStylusAvailableState(penWritingActive, afterResume);

        // DisplayModeDirector handles the global <=120 Hz cap cleanly via stylus_available_state;
        // only use the 1x1 FLAG_NOT_TOUCHABLE overlay if user explicitly chose 60 Hz power saving.
        if (penWritingActive && PEN_REFRESH_RATE_60.equals(refreshMode)) {
            mSixtyHzConstraintActive = true;
            applySixtyHzConstraint();
        } else {
            removeSixtyHzConstraint();
        }
    }

    private void checkPogoAttach() {
        boolean connected = KeyboardController.isPogoKeyboardConnected(this);
        if (connected && !mWasPogoConnected) {
            mHandler.postDelayed(() -> KeyboardController.restoreAll(PenUtilsService.this), 400);
        }
        mWasPogoConnected = connected;
    }

    private void applySixtyHzConstraint() {
        if (mRefreshRateWindow == null) {
            mRefreshRateWindow = new View(this);
            mRefreshRateWindow.setImportantForAccessibility(
                    View.IMPORTANT_FOR_ACCESSIBILITY_NO_HIDE_DESCENDANTS);
        }

        WindowManager.LayoutParams params = new WindowManager.LayoutParams(
                1,
                1,
                WindowManager.LayoutParams.TYPE_SYSTEM_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
                PixelFormat.TRANSPARENT);
        params.gravity = Gravity.TOP | Gravity.LEFT;
        params.x = -1;
        params.y = -1;
        params.preferredMaxDisplayRefreshRate = 60;
        params.setTitle("LenovoParts pen 60Hz cap");

        try {
            if (mRefreshRateWindowAdded) {
                mWindowManager.updateViewLayout(mRefreshRateWindow, params);
            } else {
                mWindowManager.addView(mRefreshRateWindow, params);
                mRefreshRateWindowAdded = true;
            }
            mRefreshRateRetryCount = 0;
            mHandler.removeCallbacks(mRefreshRateRetry);
        } catch (RuntimeException e) {
            Log.w(TAG, "Unable to apply 60Hz stylus power-saving cap", e);
            scheduleRefreshRateRetry();
        }
    }

    private void removeSixtyHzConstraint() {
        mSixtyHzConstraintActive = false;
        mHandler.removeCallbacks(mRefreshRateRetry);
        mRefreshRateRetryCount = 0;
        View view = mRefreshRateWindow;
        boolean wasAdded = mRefreshRateWindowAdded;
        mRefreshRateWindow = null;
        mRefreshRateWindowAdded = false;
        if (view != null && wasAdded && mWindowManager != null) {
            try {
                mWindowManager.removeViewImmediate(view);
            } catch (RuntimeException e) {
                Log.w(TAG, "Unable to remove 60Hz stylus cap", e);
            }
        }
    }

    private void scheduleRefreshRateRetry() {
        if (!mSixtyHzConstraintActive || mRefreshRateRetryCount >= REFRESH_RATE_MAX_RETRIES) {
            return;
        }
        mRefreshRateRetryCount++;
        mHandler.removeCallbacks(mRefreshRateRetry);
        mHandler.postDelayed(mRefreshRateRetry, REFRESH_RATE_RETRY_DELAY_MS);
    }

    private final Runnable mRefreshRateRetry = () -> {
        if (mSixtyHzConstraintActive) {
            applySixtyHzConstraint();
        }
    };

    private final InputDeviceListener mInputDeviceListener = new InputDeviceListener() {
        @Override
        public void onInputDeviceAdded(int id) {
            refreshPenMode();
            checkPogoAttach();
        }

        @Override
        public void onInputDeviceRemoved(int id) {
            refreshPenMode();
            checkPogoAttach();
        }

        @Override
        public void onInputDeviceChanged(int id) {
            refreshPenMode();
            checkPogoAttach();
        }
    };

    private final OnSharedPreferenceChangeListener mSharedPrefsListener = (prefs, key) -> {
        if (STYLUS_KEY.equals(key)) {
            mIsPenModeForced = prefs.getBoolean(STYLUS_KEY, true);
            refreshPenMode();
        } else if (STYLUS_PEN_TYPE_KEY.equals(key)) {
            mLastAppliedPenType = "";
            refreshPenMode();
        } else if (STYLUS_WAKEUP_KEY.equals(key)) {
            boolean screenOn = (mPowerManager == null) || mPowerManager.isInteractive();
            applyPenWakeupNodes(screenOn);
        } else if (STYLUS_REFRESH_RATE_KEY.equals(key)) {
            refreshPenMode();
        }
    };
}
