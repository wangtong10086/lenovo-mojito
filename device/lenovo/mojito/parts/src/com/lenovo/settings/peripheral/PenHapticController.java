/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.peripheral;

import android.app.ActivityManager;
import android.app.haptic.IStylusEventListener;
import android.app.haptic.IStylusKeyEventListener;
import android.app.haptic.IZuiPenHapticManager;
import android.app.haptic.ZuiPenHapticManager;
import android.app.pen.audio.IPenAudioManager;
import android.app.pen.button.IPenButtonManager;
import android.app.pen.recorder.IPenRecorderManager;
import android.content.ContentResolver;
import android.content.Context;
import android.database.ContentObserver;
import android.graphics.Rect;
import android.hardware.input.InputManager;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Log;
import android.view.Display;
import android.view.InputEvent;
import android.view.InputEventReceiver;
import android.view.InputMonitor;
import android.view.MotionEvent;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;

/**
 * Coordinates Lenovo Tab Pen Pro 2 ({@code 17EF:622E}) realistic pen-on-paper writing haptics:
 * <ul>
 *   <li>Registers as the system backend for {@code "zui_pen_haptic"}
 *       ({@link IZuiPenHapticManager}) so GoodNotes, NoteIn, Touchnotes_HD, HSJPRO, and PenSDK
 *       bind cleanly with zero missing-service crashes.</li>
 *   <li>Arms kernel {@code /proc/haptics} ({@code nvt_36xxx.ko} SPI {@code [0x7C, 0x01]} +
 *       {@code ABS_PRESSURE} 8191 reconfig) strictly guarded against active screen touches
 *       ({@code mPenTouching}), deferring writes until {@code ACTION_UP}.</li>
 *   <li>Controls Tab Pen Pro 2's linear motor BLE GATT service
 *       {@code 00000000-000f-11e1-9ab4-0002a5d5c51b} via {@link PenBleGattController}.</li>
 *   <li>Runs a lightweight, non-pilfering {@code MONITOR_INPUT} spy monitor strictly while
 *       writing mode is active to track {@code mPenTouching}, detect {@code TOOL_TYPE_ERASER},
 *       and deliver automatic pen-on-paper textures in non-SDK apps while yielding seamlessly to
 *       SDK apps registered via {@code setHapticSdkPackage}.</li>
 * </ul>
 */
public final class PenHapticController {

    private static final String TAG = "LenovoPenHaptic";

    // Stock ZUXOS Settings.Global keys (verified in PenService.apk & ZuiPenHapticService)
    public static final String SETTING_HAPTIC_FEEDBACK = "pen_haptic_feedback";
    public static final String SETTING_HAPTIC_SOUND = "pen_haptic_sound";
    public static final String SETTING_HAPTIC_BRUSH = "pen_haptic_brush";
    public static final String SETTING_HAPTIC_LEVEL = "pen_haptic_level";
    public static final String SETTING_HOVER_HAPTIC = "pen_hover_haptic";

    // Continuous waveform IDs (0x20..0x2d; +5 when pen_haptic_sound == 0 for 0x20..0x24)
    public static final int WAVE_BALLPEN = 0x20;
    public static final int WAVE_PENCIL = 0x21;
    public static final int WAVE_CHISEL_MARKER = 0x22;
    public static final int WAVE_ERASER = 0x23;
    public static final int WAVE_LENOVO_BRUSH = 0x24;
    public static final int WAVE_ART_PEN = 0x2a;
    public static final int WAVE_FINE_MARKER = 0x2b;
    public static final int WAVE_CALLIGRAPHY = 0x2c;
    public static final int WAVE_PAINT = 0x2d;

    // Discrete impact effect IDs (00000008 IMP)
    public static final int IMP_CLICK = 0x01;
    public static final int IMP_CONNECTED = 0x02;
    public static final int IMP_HAPTIC_ENABLED = 0x03;
    public static final int IMP_BRUSH_CHANGE = 0x04;
    public static final int IMP_TEXT_FOCUS = 0x05;
    public static final int IMP_RECOG_DONE = 0x06;
    public static final int IMP_PRESS = 0x07;
    public static final int IMP_EDGE_WARNING = 0x40;

    public static final int DEFAULT_BRUSH = WAVE_PENCIL;
    public static final int DEFAULT_LEVEL = 3; // Stock TB522FU default (range 1..5)

    private static final String HAPTICS_PROC_NODE = "/proc/haptics";
    private static final long REGISTER_RETRY_DELAY_MS = 1000L;
    private static final int MAX_REGISTER_RETRIES = 15;
    private static final long SDK_ACTIVE_GRACE_MS = 2000L;

    public interface LiveStateListener {
        void onHapticLiveStateChanged(HapticLiveState state);
    }

    public static final class HapticLiveState {
        public final boolean feedbackEnabled;
        public final boolean soundEnabled;
        public final boolean gattReady;
        public final boolean kernelReady;
        public final int brushId;
        public final int level;

        public HapticLiveState(boolean feedbackEnabled, boolean soundEnabled, boolean gattReady,
                boolean kernelReady, int brushId, int level) {
            this.feedbackEnabled = feedbackEnabled;
            this.soundEnabled = soundEnabled;
            this.gattReady = gattReady;
            this.kernelReady = kernelReady;
            this.brushId = brushId;
            this.level = level;
        }

        public boolean isReady() {
            return feedbackEnabled && gattReady && kernelReady;
        }
    }

    private static final CopyOnWriteArrayList<LiveStateListener> sListeners =
            new CopyOnWriteArrayList<>();
    private static volatile HapticLiveState sLatestState =
            new HapticLiveState(true, true, false, false, DEFAULT_BRUSH, DEFAULT_LEVEL);
    private static volatile PenHapticController sInstance;

    public static HapticLiveState getLatestState() {
        return sLatestState;
    }

    public static void addStateListener(LiveStateListener listener) {
        if (listener != null && !sListeners.contains(listener)) {
            sListeners.add(listener);
        }
    }

    public static void removeStateListener(LiveStateListener listener) {
        if (listener != null) {
            sListeners.remove(listener);
        }
    }

    public static void playPreviewImpact(int effectId) {
        playPreviewImpact(effectId, -1);
    }

    public static void playPreviewImpact(int effectId, int levelOverride) {
        PenHapticController inst = sInstance;
        if (inst != null) {
            inst.playPreviewImpactInternal(effectId, levelOverride);
        }
    }

    public static void seedDefaultSettingsIfUnset(Context context) {
        ContentResolver cr = context.getContentResolver();
        try {
            if (Settings.Global.getString(cr, SETTING_HAPTIC_FEEDBACK) == null) {
                Settings.Global.putInt(cr, SETTING_HAPTIC_FEEDBACK, 1);
            }
            if (Settings.Global.getString(cr, SETTING_HAPTIC_SOUND) == null) {
                Settings.Global.putInt(cr, SETTING_HAPTIC_SOUND, 1);
            }
            if (Settings.Global.getString(cr, SETTING_HAPTIC_BRUSH) == null) {
                Settings.Global.putInt(cr, SETTING_HAPTIC_BRUSH, DEFAULT_BRUSH);
            }
            if (Settings.Global.getString(cr, SETTING_HAPTIC_LEVEL) == null) {
                Settings.Global.putInt(cr, SETTING_HAPTIC_LEVEL, DEFAULT_LEVEL);
            }
            if (Settings.Global.getString(cr, SETTING_HOVER_HAPTIC) == null) {
                Settings.Global.putInt(cr, SETTING_HOVER_HAPTIC, 1);
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "Unable to seed default pen_haptic_* Settings.Global values", e);
        }
    }

    public static boolean isFeedbackEnabled(Context context) {
        return Settings.Global.getInt(context.getContentResolver(), SETTING_HAPTIC_FEEDBACK, 1)
                != 0;
    }

    public static void setFeedbackEnabled(Context context, boolean enabled) {
        Settings.Global.putInt(
                context.getContentResolver(), SETTING_HAPTIC_FEEDBACK, enabled ? 1 : 0);
    }

    public static boolean isSoundEnabled(Context context) {
        return Settings.Global.getInt(context.getContentResolver(), SETTING_HAPTIC_SOUND, 1) != 0;
    }

    public static void setSoundEnabled(Context context, boolean enabled) {
        Settings.Global.putInt(
                context.getContentResolver(), SETTING_HAPTIC_SOUND, enabled ? 1 : 0);
    }

    public static int getDefaultBrush(Context context) {
        int val = Settings.Global.getInt(
                context.getContentResolver(), SETTING_HAPTIC_BRUSH, DEFAULT_BRUSH);
        return isValidBrushId(val) ? val : DEFAULT_BRUSH;
    }

    public static void setDefaultBrush(Context context, int brushId) {
        if (isValidBrushId(brushId)) {
            Settings.Global.putInt(context.getContentResolver(), SETTING_HAPTIC_BRUSH, brushId);
        }
    }

    public static int getLevel(Context context) {
        int val = Settings.Global.getInt(
                context.getContentResolver(), SETTING_HAPTIC_LEVEL, DEFAULT_LEVEL);
        return Math.max(1, Math.min(5, val));
    }

    public static void setLevel(Context context, int level) {
        Settings.Global.putInt(
                context.getContentResolver(), SETTING_HAPTIC_LEVEL,
                Math.max(1, Math.min(5, level)));
    }

    private static boolean isValidBrushId(int id) {
        return (id >= WAVE_BALLPEN && id <= WAVE_PAINT);
    }

    private final Context mContext;
    private final Handler mHandler;
    private final PenBleGattController mGattController;
    private final InputManager mInputManager;
    private final ActivityManager mActivityManager;

    private final Set<Integer> mSdkPids = ConcurrentHashMap.newKeySet();
    private final Map<Integer, Boolean> mPidUseHaptic = new ConcurrentHashMap<>();

    private boolean mStarted;
    private boolean mFeedbackEnabled = true;
    private boolean mSoundEnabled = true;
    private boolean mHoverHapticEnabled = true;
    private int mDefaultBrush = DEFAULT_BRUSH;
    private int mLevel = DEFAULT_LEVEL;

    private boolean mGattHapticReady;
    private boolean mKernelHapticsReady;
    private int mLastAppliedKernelHaptics = -1;
    private int mPendingKernelHaptics = -1;
    private boolean mPenWritingActive;
    private boolean mScreenOn = true;

    private volatile boolean mPenTouching;
    private volatile int mCurrentToolType = MotionEvent.TOOL_TYPE_STYLUS;
    private volatile long mLastSdkControlUptimeMs;
    private volatile boolean mUseHapticGlobal = true;

    // Continuous waveform deduplication state (main-handler confined)
    private boolean mContinuousArmed;
    private int mLastConWaveform = -1;
    private int mLastConLevel = -1;
    private int mLastConStartFriction = -1;
    private int mLastConToolFlag = -1;

    private IBinder mSystemServiceBinder;
    private int mRegisterRetries;
    private ContentObserver mSettingsObserver;
    private InputMonitor mInputMonitor;
    private StylusEdgeEventReceiver mInputReceiver;

    private final Runnable mRegisterRetryRunnable = this::registerWithSystemService;

    private final IBinder.DeathRecipient mSystemDeathRecipient = this::onSystemServiceDied;

    private void onSystemServiceDied() {
        mHandler.post(() -> {
            Log.w(TAG, "zui_pen_haptic system service died; scheduling re-registration");
            mSystemServiceBinder = null;
            mRegisterRetries = 0;
            if (mStarted) {
                mHandler.removeCallbacks(mRegisterRetryRunnable);
                mHandler.postDelayed(mRegisterRetryRunnable, REGISTER_RETRY_DELAY_MS);
            }
        });
    }

    /**
     * Binder backend registered with {@code system_server}'s {@code ZuiPenHapticService}.
     * Transactions 1..12 match stock {@code IZuiPenHapticManager} ABI 1:1; 13..14 handle internal
     * backend registration and caller-PID-preserving {@code setUseHaptic}.
     */
    private final IZuiPenHapticManager.Stub mBackendStub = new IZuiPenHapticManager.Stub() {
        @Override
        public boolean isHapticReady() {
            return mFeedbackEnabled && mGattHapticReady && mKernelHapticsReady;
        }

        @Override
        public boolean setHapticImpactParams(int id, int level, int repeatCount, int cutoffTime) {
            if (!isHapticReady()) {
                return false;
            }
            boolean validId = (id >= IMP_CLICK && id <= IMP_PRESS) || id == IMP_EDGE_WARNING;
            if (!validId || level < 0 || level > 5 || cutoffTime < 0 || cutoffTime > 300) {
                Log.w(TAG, "Ignoring invalid impact params id=" + id + " level=" + level
                        + " repeat=" + repeatCount + " cutoff=" + cutoffTime);
                return false;
            }
            int effectiveLevel = (level == 0) ? mLevel : level;
            int rep = Math.max(1, Math.min(10, repeatCount));
            return mGattController.writeHapticImpact(id, effectiveLevel, rep);
        }

        @Override
        public boolean setHapticContinuousParams(int id, int level, int startFriction) {
            if (!isHapticReady() || !mUseHapticGlobal) {
                return false;
            }
            if (!isValidBrushId(id) || level < 0 || level > 5
                    || (startFriction != 0 && startFriction != 1)) {
                Log.w(TAG, "Ignoring invalid continuous params id=0x"
                        + Integer.toHexString(id) + " level=" + level
                        + " friction=" + startFriction);
                return false;
            }
            mLastSdkControlUptimeMs = SystemClock.uptimeMillis();
            final int effectiveLevel = (level == 0) ? mLevel : level;
            final int toolType = mCurrentToolType;
            mHandler.post(() -> applyContinuousHapticLocked(
                    id, effectiveLevel, startFriction, toolType, "sdk"));
            return true;
        }

        @Override
        public boolean stopHaptic(int hapticType) {
            mLastSdkControlUptimeMs = SystemClock.uptimeMillis();
            mHandler.post(() -> stopContinuousHapticLocked("sdk-stop(" + hapticType + ")"));
            return mGattHapticReady;
        }

        @Override
        public void setHapticSdkPackage(int pid) {
            if (pid > 0) {
                mSdkPids.add(pid);
                mPidUseHaptic.putIfAbsent(pid, Boolean.TRUE);
                Log.i(TAG, "Registered SDK haptic client pid=" + pid);
            }
        }

        @Override
        public void setUseHaptic(boolean use) {
            mUseHapticGlobal = use;
            if (!use) {
                mHandler.post(() -> stopContinuousHapticLocked("setUseHaptic(false)"));
            }
        }

        @Override
        public void setEraserRect(List<Rect> rectList, List<Rect> unEraserList) {
            // Optional stock no-op
        }

        @Override
        public boolean registerStylusKeyEventListener(IStylusKeyEventListener listener) {
            return false;
        }

        @Override
        public boolean registerStylusEventListener(IStylusEventListener listener) {
            return false;
        }

        @Override
        public IPenButtonManager getPenButtonManager() {
            return null;
        }

        @Override
        public IPenRecorderManager getPenRecorderManager() {
            return null;
        }

        @Override
        public IPenAudioManager getPenAudioManager() {
            return null;
        }

        @Override
        public void registerBackend(IZuiPenHapticManager backend) {
            // Handled exclusively by system_server ZuiPenHapticService
        }

        @Override
        public void setUseHapticForPid(int pid, boolean use) {
            if (pid > 0) {
                mSdkPids.add(pid);
                mPidUseHaptic.put(pid, use);
                Log.i(TAG, "SDK client pid=" + pid + " setUseHaptic=" + use);
            }
            if (!use) {
                mHandler.post(() -> stopContinuousHapticLocked("setUseHapticForPid(" + pid + ")"));
            }
        }
    };

    public PenHapticController(Context context, PenBleGattController gattController) {
        mContext = context.getApplicationContext();
        mHandler = new Handler(Looper.getMainLooper());
        mGattController = gattController;
        mInputManager = mContext.getSystemService(InputManager.class);
        mActivityManager = mContext.getSystemService(ActivityManager.class);
    }

    public void start() {
        if (mStarted) {
            return;
        }
        mStarted = true;
        sInstance = this;

        seedDefaultSettingsIfUnset(mContext);
        reloadSettingsLocked();
        mGattController.setHapticMasterEnabled(mFeedbackEnabled);

        mSettingsObserver = new ContentObserver(mHandler) {
            @Override
            public void onChange(boolean selfChange) {
                onSettingsChangedLocked();
            }
        };
        ContentResolver cr = mContext.getContentResolver();
        cr.registerContentObserver(
                Settings.Global.getUriFor(SETTING_HAPTIC_FEEDBACK), false, mSettingsObserver);
        cr.registerContentObserver(
                Settings.Global.getUriFor(SETTING_HAPTIC_SOUND), false, mSettingsObserver);
        cr.registerContentObserver(
                Settings.Global.getUriFor(SETTING_HAPTIC_BRUSH), false, mSettingsObserver);
        cr.registerContentObserver(
                Settings.Global.getUriFor(SETTING_HAPTIC_LEVEL), false, mSettingsObserver);
        cr.registerContentObserver(
                Settings.Global.getUriFor(SETTING_HOVER_HAPTIC), false, mSettingsObserver);

        mRegisterRetries = 0;
        registerWithSystemService();
        publishLiveStateLocked();
    }

    public void stop() {
        if (!mStarted) {
            return;
        }
        mStarted = false;
        if (sInstance == this) {
            sInstance = null;
        }
        mHandler.removeCallbacksAndMessages(null);
        disposeSpyMonitorLocked();
        if (mSettingsObserver != null) {
            mContext.getContentResolver().unregisterContentObserver(mSettingsObserver);
            mSettingsObserver = null;
        }
        unregisterFromSystemService();
        mPenTouching = false;
        writeKernelHapticsImmediate(0);
    }

    public void onHapticGattReadyChanged(boolean ready) {
        mHandler.post(() -> {
            mGattHapticReady = ready;
            Log.i(TAG, "Pen haptic GATT ready=" + ready + " (feedback=" + mFeedbackEnabled + ")");
            if (!ready) {
                mPenTouching = false;
                resetContinuousDedupLocked();
            } else {
                mGattController.setHapticMasterEnabled(mFeedbackEnabled);
            }
            syncKernelHapticsLocked();
            updateSpyMonitorStateLocked();
            publishLiveStateLocked();
        });
    }

    public void onPenWritingActiveChanged(boolean active) {
        mHandler.post(() -> {
            if (mPenWritingActive == active) {
                return;
            }
            mPenWritingActive = active;
            if (!active) {
                stopContinuousHapticLocked("writing-inactive");
            }
            updateSpyMonitorStateLocked();
        });
    }

    public void onTouchInformationReceived(String touchInfoHex) {
        if (touchInfoHex != null && !touchInfoHex.isEmpty()) {
            mGattController.sendTouchInformation(touchInfoHex);
        }
    }

    public void onScreenOff() {
        mHandler.post(() -> {
            mScreenOn = false;
            mPenTouching = false;
            stopContinuousHapticLocked("screen-off");
            disposeSpyMonitorLocked();
        });
    }

    public void onScreenOn() {
        mHandler.post(() -> {
            mScreenOn = true;
            updateSpyMonitorStateLocked();
        });
    }

    private void playPreviewImpactInternal(int effectId, int levelOverride) {
        long delayMs = (effectId == IMP_HAPTIC_ENABLED) ? 250L : 0L;
        mHandler.postDelayed(() -> {
            if (!mStarted || !mGattHapticReady) {
                return;
            }
            reloadSettingsLocked();
            if (!mFeedbackEnabled) {
                return;
            }
            int lvl = (levelOverride >= 1 && levelOverride <= 5) ? levelOverride : mLevel;
            mGattController.writeHapticImpact(effectId, lvl, 1);
        }, delayMs);
    }

    private void reloadSettingsLocked() {
        ContentResolver cr = mContext.getContentResolver();
        mFeedbackEnabled = Settings.Global.getInt(cr, SETTING_HAPTIC_FEEDBACK, 1) != 0;
        mSoundEnabled = Settings.Global.getInt(cr, SETTING_HAPTIC_SOUND, 1) != 0;
        int brush = Settings.Global.getInt(cr, SETTING_HAPTIC_BRUSH, DEFAULT_BRUSH);
        mDefaultBrush = isValidBrushId(brush) ? brush : DEFAULT_BRUSH;
        int lvl = Settings.Global.getInt(cr, SETTING_HAPTIC_LEVEL, DEFAULT_LEVEL);
        mLevel = Math.max(1, Math.min(5, lvl));
        mHoverHapticEnabled = Settings.Global.getInt(cr, SETTING_HOVER_HAPTIC, 1) != 0;
    }

    private void onSettingsChangedLocked() {
        boolean prevFeedback = mFeedbackEnabled;
        reloadSettingsLocked();
        if (prevFeedback != mFeedbackEnabled) {
            Log.i(TAG, "pen_haptic_feedback changed -> " + mFeedbackEnabled);
            mGattController.setHapticMasterEnabled(mFeedbackEnabled);
            if (!mFeedbackEnabled) {
                stopContinuousHapticLocked("feedback-disabled");
            }
            syncKernelHapticsLocked();
            updateSpyMonitorStateLocked();
        } else if (mContinuousArmed && !isForegroundSdkManagingHaptics()) {
            // Live-apply brush / sound / intensity changes while writing in non-SDK apps.
            applyContinuousHapticLocked(
                    mDefaultBrush, mLevel, 1, mCurrentToolType, "settings-update");
        }
        publishLiveStateLocked();
    }

    private void registerWithSystemService() {
        if (!mStarted) {
            return;
        }
        IBinder binder = ServiceManager.getService(ZuiPenHapticManager.SERVICE_NAME);
        if (binder == null) {
            if (mRegisterRetries < MAX_REGISTER_RETRIES) {
                mRegisterRetries++;
                mHandler.removeCallbacks(mRegisterRetryRunnable);
                mHandler.postDelayed(mRegisterRetryRunnable, REGISTER_RETRY_DELAY_MS);
            } else {
                Log.w(TAG, "zui_pen_haptic system service not found after retries");
            }
            return;
        }
        try {
            IZuiPenHapticManager svc = IZuiPenHapticManager.Stub.asInterface(binder);
            svc.registerBackend(mBackendStub);
            binder.linkToDeath(mSystemDeathRecipient, 0);
            mSystemServiceBinder = binder;
            mRegisterRetries = 0;
            Log.i(TAG, "Registered PenHapticController backend with zui_pen_haptic service");
        } catch (RemoteException | RuntimeException e) {
            Log.w(TAG, "Failed registering backend with zui_pen_haptic", e);
            if (mRegisterRetries < MAX_REGISTER_RETRIES) {
                mRegisterRetries++;
                mHandler.removeCallbacks(mRegisterRetryRunnable);
                mHandler.postDelayed(mRegisterRetryRunnable, REGISTER_RETRY_DELAY_MS);
            }
        }
    }

    private void unregisterFromSystemService() {
        IBinder binder = mSystemServiceBinder;
        mSystemServiceBinder = null;
        if (binder == null) {
            return;
        }
        try {
            binder.unlinkToDeath(mSystemDeathRecipient, 0);
        } catch (RuntimeException ignored) {
            // No-op
        }
        try {
            IZuiPenHapticManager.Stub.asInterface(binder).registerBackend(null);
        } catch (RemoteException | RuntimeException ignored) {
            // No-op
        }
    }

    /**
     * Synchronizes kernel {@code /proc/haptics} ({@code nvt_36xxx.ko} SPI {@code [0x7C, val]} +
     * {@code ABS_PRESSURE} 8191 reconfig). Strictly NEVER writes while {@code mPenTouching} is
     * {@code true}, deferring to {@code ACTION_UP} so active strokes are never dropped.
     */
    private void syncKernelHapticsLocked() {
        int desired = (mGattHapticReady && mFeedbackEnabled) ? 1 : 0;
        if (desired == mLastAppliedKernelHaptics && mPendingKernelHaptics == -1) {
            return;
        }
        if (mPenTouching) {
            mPendingKernelHaptics = desired;
            Log.i(TAG, "Deferring /proc/haptics=" + desired + " until ACTION_UP (pen touching)");
            return;
        }
        writeKernelHapticsImmediate(desired);
    }

    private void writeKernelHapticsImmediate(int val) {
        mPendingKernelHaptics = -1;
        File file = new File(HAPTICS_PROC_NODE);
        if (!file.exists() || !file.canWrite()) {
            Log.w(TAG, "Cannot write '" + val + "' to " + HAPTICS_PROC_NODE
                    + " (exists=" + file.exists() + ", canWrite=" + file.canWrite() + ")");
            mKernelHapticsReady = false;
            return;
        }
        try (FileOutputStream fos = new FileOutputStream(file)) {
            fos.write(Integer.toString(val).getBytes(StandardCharsets.US_ASCII));
            fos.flush();
            mLastAppliedKernelHaptics = val;
            mKernelHapticsReady = (val == 1);
            Log.i(TAG, "Setting /proc/haptics=" + val
                    + (val == 1 ? " (TDDI haptic sync + 8191 pressure armed)" : " (disabled)"));
        } catch (IOException | SecurityException e) {
            Log.w(TAG, "Failed writing '" + val + "' to " + HAPTICS_PROC_NODE, e);
            mKernelHapticsReady = false;
        }
    }

    private void updateSpyMonitorStateLocked() {
        boolean shouldRun = mStarted && mScreenOn && mPenWritingActive
                && mFeedbackEnabled && mGattHapticReady;
        if (shouldRun) {
            if (mInputMonitor == null && mInputManager != null) {
                try {
                    mInputMonitor = mInputManager.monitorGestureInput(
                            "LenovoPenHapticSpy", Display.DEFAULT_DISPLAY);
                    mInputReceiver = new StylusEdgeEventReceiver(
                            mInputMonitor.getInputChannel(), mHandler.getLooper());
                    Log.i(TAG, "Started non-pilfering stylus haptic spy monitor");
                } catch (RuntimeException e) {
                    Log.w(TAG, "Unable to start stylus haptic spy monitor", e);
                    disposeSpyMonitorLocked();
                }
            }
        } else {
            disposeSpyMonitorLocked();
        }
    }

    private void disposeSpyMonitorLocked() {
        if (mInputReceiver != null) {
            try {
                mInputReceiver.dispose();
            } catch (RuntimeException ignored) {
                // No-op
            }
            mInputReceiver = null;
        }
        if (mInputMonitor != null) {
            try {
                mInputMonitor.dispose();
            } catch (RuntimeException ignored) {
                // No-op
            }
            mInputMonitor = null;
            Log.i(TAG, "Stopped stylus haptic spy monitor");
        }
    }

    private int resolveEffectiveWaveform(int requestedId, int toolType) {
        if (toolType == MotionEvent.TOOL_TYPE_ERASER) {
            return mSoundEnabled ? WAVE_ERASER : (WAVE_ERASER + 5);
        }
        if (!mSoundEnabled && requestedId >= WAVE_BALLPEN && requestedId <= WAVE_LENOVO_BRUSH) {
            return requestedId + 5;
        }
        return requestedId;
    }

    private void applyContinuousHapticLocked(int requestedId, int level, int startFriction,
            int toolType, String source) {
        if (!mFeedbackEnabled || !mGattHapticReady || !mKernelHapticsReady) {
            return;
        }
        int effectiveId = resolveEffectiveWaveform(requestedId, toolType);
        // Critical for Tab Pen Pro 2 (penType == 4): byte[3] = 0x01 stylus, 0x00 eraser!
        int toolFlag = (toolType == MotionEvent.TOOL_TYPE_ERASER) ? 0x00 : 0x01;
        if (mContinuousArmed
                && mLastConWaveform == effectiveId
                && mLastConLevel == level
                && mLastConStartFriction == startFriction
                && mLastConToolFlag == toolFlag) {
            return;
        }
        if (mGattController.writeHapticContinuous(effectiveId, level, startFriction, toolFlag)) {
            mContinuousArmed = true;
            mLastConWaveform = effectiveId;
            mLastConLevel = level;
            mLastConStartFriction = startFriction;
            mLastConToolFlag = toolFlag;
            Log.i(TAG, "Armed continuous haptic (" + source + "): wave=0x"
                    + Integer.toHexString(effectiveId) + " level=" + level
                    + " friction=" + startFriction + " toolFlag=" + toolFlag);
        }
    }

    private void stopContinuousHapticLocked(String reason) {
        boolean wasArmed = mContinuousArmed;
        resetContinuousDedupLocked();
        if (wasArmed && mGattHapticReady) {
            Log.i(TAG, "Stopping continuous haptic (" + reason + ")");
            mGattController.stopHapticContinuous();
        }
    }

    private void resetContinuousDedupLocked() {
        mContinuousArmed = false;
        mLastConWaveform = -1;
        mLastConLevel = -1;
        mLastConStartFriction = -1;
        mLastConToolFlag = -1;
    }

    /**
     * Yields automatic default writing textures whenever an SDK-integrated note app (e.g.
     * GoodNotes, NoteIn, Touchnotes_HD, HSJPRO) is actively managing haptics in the foreground.
     */
    private boolean isForegroundSdkManagingHaptics() {
        if (SystemClock.uptimeMillis() - mLastSdkControlUptimeMs <= SDK_ACTIVE_GRACE_MS) {
            return true;
        }
        if (mSdkPids.isEmpty() || mActivityManager == null) {
            return false;
        }
        try {
            List<ActivityManager.RunningAppProcessInfo> procs =
                    mActivityManager.getRunningAppProcesses();
            if (procs == null) {
                return false;
            }
            for (ActivityManager.RunningAppProcessInfo info : procs) {
                if (info.importance == ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND
                        && mSdkPids.contains(info.pid)) {
                    return true;
                }
            }
        } catch (RuntimeException ignored) {
            // Fall back to default writing haptics
        }
        return false;
    }

    private void publishLiveStateLocked() {
        HapticLiveState snap = new HapticLiveState(
                mFeedbackEnabled,
                mSoundEnabled,
                mGattHapticReady,
                mKernelHapticsReady,
                mDefaultBrush,
                mLevel);
        sLatestState = snap;
        for (LiveStateListener listener : sListeners) {
            try {
                listener.onHapticLiveStateChanged(snap);
            } catch (RuntimeException e) {
                Log.w(TAG, "Haptic LiveStateListener error", e);
            }
        }
    }

    /**
     * Non-pilfering edge-event observer (runs on main looper). Ignores finger touches and ignores
     * steady {@code ACTION_MOVE}/{@code ACTION_HOVER_MOVE} frames except on stylus/eraser flips.
     */
    private final class StylusEdgeEventReceiver extends InputEventReceiver {

        StylusEdgeEventReceiver(android.view.InputChannel channel, Looper looper) {
            super(channel, looper);
        }

        @Override
        public void onInputEvent(InputEvent event) {
            try {
                if (!(event instanceof MotionEvent)) {
                    return;
                }
                MotionEvent me = (MotionEvent) event;
                if (me.getPointerCount() <= 0) {
                    return;
                }
                int toolType = me.getToolType(0);
                if (toolType != MotionEvent.TOOL_TYPE_STYLUS
                        && toolType != MotionEvent.TOOL_TYPE_ERASER) {
                    return;
                }

                int action = me.getActionMasked();
                switch (action) {
                    case MotionEvent.ACTION_DOWN:
                        mPenTouching = true;
                        mCurrentToolType = toolType;
                        if (!isForegroundSdkManagingHaptics()) {
                            applyContinuousHapticLocked(
                                    mDefaultBrush, mLevel, 1, toolType, "default-down");
                        }
                        break;
                    case MotionEvent.ACTION_UP:
                    case MotionEvent.ACTION_CANCEL:
                        mPenTouching = false;
                        if (mPendingKernelHaptics != -1) {
                            syncKernelHapticsLocked();
                            publishLiveStateLocked();
                        }
                        if (!mHoverHapticEnabled && !isForegroundSdkManagingHaptics()) {
                            stopContinuousHapticLocked("default-up");
                        }
                        break;
                    case MotionEvent.ACTION_HOVER_ENTER:
                        mCurrentToolType = toolType;
                        if (mHoverHapticEnabled && !isForegroundSdkManagingHaptics()) {
                            applyContinuousHapticLocked(
                                    mDefaultBrush, mLevel, 1, toolType, "default-hover-enter");
                        }
                        break;
                    case MotionEvent.ACTION_HOVER_EXIT:
                        if (mHoverHapticEnabled && !mPenTouching
                                && !isForegroundSdkManagingHaptics()) {
                            stopContinuousHapticLocked("default-hover-exit");
                        }
                        break;
                    case MotionEvent.ACTION_MOVE:
                    case MotionEvent.ACTION_HOVER_MOVE:
                        if (toolType != mCurrentToolType) {
                            mCurrentToolType = toolType;
                            if (mContinuousArmed && !isForegroundSdkManagingHaptics()) {
                                applyContinuousHapticLocked(
                                        mDefaultBrush, mLevel, 1, toolType, "tool-flip");
                            }
                        }
                        break;
                    default:
                        break;
                }
            } finally {
                finishInputEvent(event, /* handled= */ false);
            }
        }
    }
}
