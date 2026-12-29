package com.lenovo.mojito.extdisplay.helper;

import android.app.ActivityManager;
import android.app.ActivityTaskManager;
import android.app.ActivityThread;
import android.app.ContentProviderHolder;
import android.app.IActivityManager;
import android.app.IActivityTaskManager;
import android.app.KeyguardManager;
import android.app.TaskStackListener;
import android.app.WindowConfiguration;
import android.content.AttributionSource;
import android.content.ComponentName;
import android.content.Context;
import android.content.IContentProvider;
import android.content.Intent;
import android.hardware.display.DisplayManager;
import android.hardware.display.DisplayManagerGlobal;
import android.hardware.display.DisplayTopology;
import android.hardware.display.IDisplayManager;
import android.hardware.display.IDisplayManagerCallback;
import android.media.AudioManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Binder;
import android.os.Bundle;
import android.os.DeadObjectException;
import android.os.FileObserver;
import android.os.IBinder;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.os.SELinux;
import android.os.ServiceManager;
import android.os.SystemClock;
import android.os.UserHandle;
import android.provider.Settings;
import android.system.Os;
import android.util.Log;
import android.view.Display;
import android.view.DisplayInfo;

import com.android.internal.os.ApplicationSharedMemory;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Privileged root app_process backend daemon for Lenovo Legion Y900 13 (mojito) External Display.
 *
 * Owns:
 *  - Item 1: Android 16 DisplayTopology primary display switching + focus/launch alignment
 *  - Item 3: External Monitor Brightness Engine (DDC/CI auto-probe + HWC SurfaceControl dim layer)
 *  - Item 2 backend: Android active-display brightness/volume key routing + fast OSD triggers
 *
 * Serves root-only AF_UNIX JSON-RPC on /data/misc/mojito/extdisplay/ext_ctrl.sock (0600 root:root)
 * and uses zero-CPU inotify FileObservers for MojitoExtDisplay brightness_cmd and Linux foreground
 * state coordination.
 */
public final class Main {
    private static final String TAG = "MojitoExtHelper";

    private static final String CFG_DIR = "/data/misc/mojito/extdisplay";
    private static final String CFG_FILE = CFG_DIR + "/config";
    private static final String RUNTIME_ENV_FILE = CFG_DIR + "/runtime.env";
    private static final String DEFAULT_SOCKET_PATH = CFG_DIR + "/ext_ctrl.sock";

    private static final String APP_PKG = "com.lenovo.mojito.extdisplay";
    private static final String APP_RECEIVER_CLS = APP_PKG + ".StateReceiver";
    private static final String APP_FILES_DIR = "/data/misc/mojito/extdisplay/ipc";
    private static final String STATE_FILE = APP_FILES_DIR + "/state";
    private static final String BRIGHTNESS_CMD_NAME = "brightness_cmd";
    private static final String DESKTOP_CMD_NAME = "desktop_cmd";

    private static final String LINUX_RUN_DIR = "/mnt/linux_ipc";
    private static final String LINUX_FG_NAME = "linux_foreground";
    private static final String LINUX_FG_FILE = LINUX_RUN_DIR + "/" + LINUX_FG_NAME;
    private static final String TERMINAL_PKG = "com.android.virtualization.terminal";
    private static final String DISPLAY_ACTIVITY_CLS = TERMINAL_PKG + ".DisplayActivity";

    private static final String ACTION_SHOW_OSD = APP_PKG + ".ACTION_SHOW_OSD";
    private static final String ACTION_HIDE_OSD = APP_PKG + ".ACTION_HIDE_OSD";
    private static final String ACTION_DESKTOP_MODE_CHANGED = APP_PKG + ".ACTION_DESKTOP_MODE_CHANGED";
    private static final int BROADCAST_FLAGS =
            Intent.FLAG_RECEIVER_FOREGROUND | Intent.FLAG_INCLUDE_STOPPED_PACKAGES;

    // Cross-component Settings.Global contract shared with frameworks/base (SystemUI, DMS, PWM)
    private static final String GLOBAL_EXT_MODE = "mojito_ext_display_mode";
    private static final String GLOBAL_EXT_ID = "mojito_ext_display_id";
    private static final String GLOBAL_EXT_PRIMARY = "mojito_ext_display_primary";
    private static final String GLOBAL_EXT_D0_LOCKED = "mojito_ext_display_d0_locked";
    private static final String GLOBAL_EXT_SHOW_SYSUI = "mojito_ext_display_show_sysui";
    private static final String GLOBAL_EXT_BRIGHTNESS = "mojito_ext_brightness";
    private static final String WINP_ACTIVITY_CLS = APP_PKG + ".WinPActivity";
    private static final String DESKTOP_WALLPAPER_CLS =
            "com.android.wm.shell.desktopmode.DesktopWallpaperActivity";

    private static final int DEFAULT_BRIGHTNESS = 100;
    private static final int MIN_BRIGHTNESS = 10;
    private static final int MAX_BRIGHTNESS = 100;
    private static final int BRIGHTNESS_KEY_STEP = 5;
    private static final long PERSIST_DEBOUNCE_MS = 250L;

    private static final AtomicBoolean sRunning = new AtomicBoolean(true);
    private static final Object STATE_LOCK = new Object();
    private static final Object PERSIST_LOCK = new Object();
    private static final Object FILE_IO_LOCK = new Object();
    private static final Object FOCUS_TRACK_LOCK = new Object();

    private static Context sContext;
    private static IDisplayManager sDisplayManager;
    private static IActivityManager sActivityManager;
    private static AudioManager sAudioManager;
    private static KeyguardManager sKeyguard;

    private static DdcCiProbe sDdcProbe;
    private static DimOverlayEngine sDimEngine;
    private static PrimaryDisplayController sPrimaryCtrl;
    private static DesktopWindowingController sDesktopCtrl;
    private static ScheduledExecutorService sScheduler;
    private static ExecutorService sWorkPool;
    private static ExecutorService sLinuxDbusExec;

    private static FileObserver sAppFilesObserver;
    private static FileObserver sLinuxRunObserver;
    private static final Object SETTINGS_PROVIDER_LOCK = new Object();
    private static final IBinder sSettingsProviderToken = new Binder();
    private static IContentProvider sSettingsProvider;
    private static ScheduledFuture<?> sPendingPersist;
    private static ScheduledFuture<?> sPendingFastStatePatch;
    private static ScheduledFuture<?> sPendingTopologyReassert;
    private static ScheduledFuture<?> sPendingD0RestoreFast;
    private static ScheduledFuture<?> sPendingD0RestoreLate;
    private static ScheduledFuture<?> sPendingLinuxD0Apply;
    private static volatile long sLastGlobalNonStepMs = 0L;
    private static volatile long sLastTopologyReassertMs = 0L;

    // Authoritative runtime state (guarded by STATE_LOCK)
    private static String sMode = "extend";
    private static String sTargetMode = "auto";
    private static String sFreq = "120";
    private static String sPrimaryPref = "internal";
    private static int sPrimaryDisplayId = Display.DEFAULT_DISPLAY;
    private static int sExtBrightness = DEFAULT_BRIGHTNESS;
    private static String sExtBrightnessBackend = "hwc";
    private static boolean sConnected = false;
    private static int sExtDisplayId = -1;
    private static int sExtLayerStack = -1;
    private static int sExtWidth = 0;
    private static int sExtHeight = 0;
    private static String sExtName = "外接显示器";
    private static boolean sInternalOff = false;
    private static boolean sLinuxForeground = false;
    private static int sLinuxDisplayId = -1;
    private static long sLinuxFgFileMtime = -1L;
    private static long sLinuxFgFileIno = -1L;
    private static String sLastDesktopCmdSeq = "";

    // Active-display tracking in extend mode (guarded by FOCUS_TRACK_LOCK)
    private static int sLastFocusedDisplayId = Display.INVALID_DISPLAY;
    private static int sLastMouseDisplayId = Display.INVALID_DISPLAY;
    private static int sLastActiveDisplayId = Display.DEFAULT_DISPLAY;
    private static volatile int sLastRealFocusedDisplayId = Display.DEFAULT_DISPLAY;
    private static volatile boolean sLastRealFocusedIsLinux = false;

    // D0 brightness protection & multi-press burst latch when brightness key targets external display
    private static volatile float sSavedD0Brightness = Float.NaN;
    private static volatile long sSavedD0BrightnessMs = 0L;
    private static volatile float sLastKnownD0Brightness = Float.NaN;
    private static volatile float sPrevKnownD0Brightness = Float.NaN;
    private static volatile int sLastKnownD0Pct = -1;
    private static volatile int sPrevKnownD0Pct = -1;
    private static volatile long sLastD0BrightnessChangeMs = 0L;
    private static volatile long sIgnoreD0ChangeUntilMs = 0L;
    private static volatile long sExtBrightnessLatchUntilMs = 0L;
    private static volatile int sExtBrightnessLatchDisplayId = Display.INVALID_DISPLAY;
    private static volatile long sLastExtBrightnessKeyMs = 0L;
    private static volatile String sPreBurstD0TopComponent = null;
    private static final Object LINUX_D0_LOCK = new Object();
    private static int sLinuxD0TargetPct = 50;
    private static long sLinuxD0BurstUntilMs = 0L;

    private Main() {}

    public static void main(String[] args) {
        boolean selfTest = false;
        String socketPath = DEFAULT_SOCKET_PATH;

        for (int i = 0; i < args.length; i++) {
            String arg = args[i];
            if ("--self-test".equals(arg)) {
                selfTest = true;
            } else if ("--socket".equals(arg) && i + 1 < args.length) {
                socketPath = args[++i];
            } else if (arg.startsWith("--socket=")) {
                socketPath = arg.substring("--socket=".length());
            }
        }

        try {
            if (Looper.getMainLooper() == null) {
                Looper.prepareMainLooper();
            }
            try {
                ApplicationSharedMemory.setInstance(ApplicationSharedMemory.create());
            } catch (IllegalStateException ignored) {
                // Already initialized in this process
            }
            ActivityThread.initializeMainlineModules();
            ActivityThread at = ActivityThread.systemMain();
            sContext = at != null ? at.getSystemContext() : null;
            if (sContext == null) {
                System.err.println("ERROR: ActivityThread.systemMain().getSystemContext() is null");
                System.exit(2);
                return;
            }

            sDisplayManager = IDisplayManager.Stub.asInterface(
                    ServiceManager.getService(Context.DISPLAY_SERVICE));
            sActivityManager = ActivityManager.getService();
            sAudioManager = sContext.getSystemService(AudioManager.class);
            sKeyguard = sContext.getSystemService(KeyguardManager.class);

            sScheduler = Executors.newSingleThreadScheduledExecutor(r -> {
                Thread t = new Thread(r, "exthelper-sched");
                t.setDaemon(true);
                return t;
            });
            sWorkPool = Executors.newCachedThreadPool(r -> {
                Thread t = new Thread(r, "exthelper-work");
                t.setDaemon(true);
                return t;
            });
            sLinuxDbusExec = Executors.newSingleThreadExecutor(r -> {
                Thread t = new Thread(r, "exthelper-linux-dbus");
                t.setDaemon(true);
                return t;
            });

            sDdcProbe = new DdcCiProbe();
            sDimEngine = new DimOverlayEngine();
            sPrimaryCtrl = new PrimaryDisplayController(sScheduler);
            sPrimaryCtrl.setPrimaryAppliedListener(livePrimary -> {
                boolean changed;
                synchronized (STATE_LOCK) {
                    changed = (sPrimaryDisplayId != livePrimary);
                    sPrimaryDisplayId = livePrimary;
                }
                if (changed) {
                    writeRuntimeEnvAtomic();
                    patchAppStateFile();
                }
            });
            sDesktopCtrl = new DesktopWindowingController(
                    sScheduler, sWorkPool, Main::onDesktopWindowingStateChanged);

            loadConfigFromDisk();
            readLinuxForegroundFile();
            refreshDdcProbe();
            reconcileLiveDisplayState(false);

            if (selfTest) {
                runSelfTest();
                System.exit(0);
                return;
            }

            boolean initConnected;
            String initMode;
            int initExtId;
            boolean initInternalOff;
            synchronized (STATE_LOCK) {
                initConnected = sConnected;
                initMode = sMode;
                initExtId = sExtDisplayId;
                initInternalOff = sInternalOff;
            }
            sDesktopCtrl.init(sContext, initConnected, initMode, initExtId, initInternalOff);

            registerDisplayCallback();
            registerTaskStackObserver();
            publishGlobalBrightnessNow(sExtBrightness);
            ensureFileObservers();
            writeRuntimeEnvAtomic();

            final String finalSockPath = socketPath;
            Runtime.getRuntime().addShutdownHook(new Thread(() -> {
                sRunning.set(false);
                releaseSettingsProvider();
                try {
                    if (sAppFilesObserver != null) sAppFilesObserver.stopWatching();
                } catch (Throwable ignored) {
                }
                try {
                    if (sLinuxRunObserver != null) sLinuxRunObserver.stopWatching();
                } catch (Throwable ignored) {
                }
                if (sDesktopCtrl != null) {
                    sDesktopCtrl.shutdown();
                }
                if (sDimEngine != null) {
                    sDimEngine.teardown();
                }
                try {
                    Files.deleteIfExists(Paths.get(finalSockPath));
                } catch (IOException ignored) {
                }
            }, "exthelper-shutdown"));

            Thread serverThread = new Thread(() -> runSocketServer(finalSockPath), "exthelper-rpc");
            serverThread.setDaemon(false);
            serverThread.start();

            logInfo("Ready pid=" + Process.myPid()
                    + " extId=" + sExtDisplayId
                    + " brightness=" + sExtBrightness
                    + " backend=" + sExtBrightnessBackend
                    + " primary=" + sPrimaryPref + "(" + sPrimaryDisplayId + ")"
                    + " desktopWindowing=" + (sDesktopCtrl != null && sDesktopCtrl.isActive()));

            Looper.loop();
        } catch (Throwable t) {
            Log.e(TAG, "Fatal error in Main", t);
            t.printStackTrace(System.err);
            System.exit(1);
        }
    }

    private static void runSelfTest() {
        try {
            JSONObject out = new JSONObject();
            out.put("ok", true);
            out.put("pid", Process.myPid());
            out.put("uid", Process.myUid());
            out.put("displayManager", sDisplayManager != null);
            out.put("activityManager", sActivityManager != null);
            out.put("audioManager", sAudioManager != null);
            out.put("ddc", buildDdcStatusJson());
            out.put("brightness", buildBrightnessJson());
            out.put("primary", buildPrimaryJson());
            out.put("active", buildActiveDisplayJson());
            if (sDesktopCtrl != null) {
                out.put("desktopWindowing", sDesktopCtrl.buildStatusJson());
            }
            System.out.println(out.toString(2));
        } catch (Exception e) {
            e.printStackTrace(System.err);
            System.exit(1);
        }
    }

    // ---- Config & Runtime Env Persistence ----

    private static void loadConfigFromDisk() {
        Path cfg = Paths.get(CFG_FILE);
        if (!Files.isRegularFile(cfg)) {
            return;
        }
        try {
            List<String> lines = Files.readAllLines(cfg, StandardCharsets.UTF_8);
            synchronized (STATE_LOCK) {
                for (String raw : lines) {
                    String line = raw.trim();
                    int eq = line.indexOf('=');
                    if (eq <= 0 || line.startsWith("#")) continue;
                    String k = line.substring(0, eq).trim();
                    String v = line.substring(eq + 1).trim();
                    switch (k) {
                        case "MODE":
                            if (isValidMode(v)) sMode = v;
                            break;
                        case "TARGET_MODE":
                            if (!v.isEmpty()) sTargetMode = v;
                            break;
                        case "FREQ":
                            if (isValidFreq(v)) sFreq = v;
                            break;
                        case "PRIMARY":
                            if ("internal".equals(v) || "external".equals(v)) sPrimaryPref = v;
                            break;
                        case "EXT_BRIGHTNESS":
                            sExtBrightness = clampBrightness(parseIntSafe(v, DEFAULT_BRIGHTNESS));
                            break;
                        default:
                            break;
                    }
                }
            }
        } catch (Exception e) {
            logWarn("Failed loading config " + CFG_FILE, e);
        }
    }

    private static void schedulePersist() {
        synchronized (PERSIST_LOCK) {
            if (sPendingPersist != null) {
                sPendingPersist.cancel(false);
            }
            sPendingPersist = sScheduler.schedule(Main::persistConfigAndStateNow,
                    PERSIST_DEBOUNCE_MS, TimeUnit.MILLISECONDS);
        }
    }

    private static void persistConfigAndStateNow() {
        writeRuntimeEnvAtomic();
        updateConfigBrightnessAndPrimary();
        patchAppStateFile();
    }

    private static void writeRuntimeEnvAtomic() {
        String content;
        boolean desktopActive = sDesktopCtrl != null && sDesktopCtrl.isActive();
        String desktopSource = sDesktopCtrl != null
                ? sDesktopCtrl.getSource()
                : DesktopWindowingController.SOURCE_BOOT_DEFAULT;
        synchronized (STATE_LOCK) {
            content = "PRIMARY=" + sPrimaryPref + "\n"
                    + "PRIMARY_DISPLAY_ID=" + sPrimaryDisplayId + "\n"
                    + "EXT_BRIGHTNESS=" + sExtBrightness + "\n"
                    + "EXT_BRIGHTNESS_BACKEND=" + sExtBrightnessBackend + "\n"
                    + "LINUX_FOREGROUND=" + (sLinuxForeground ? "1" : "0") + "\n"
                    + "DESKTOP_WINDOWING=" + (desktopActive ? "1" : "0") + "\n"
                    + "DESKTOP_WINDOWING_SOURCE=" + desktopSource + "\n";
        }
        synchronized (FILE_IO_LOCK) {
            try {
                Path dir = Paths.get(CFG_DIR);
                if (!Files.isDirectory(dir)) {
                    Files.createDirectories(dir);
                }
                Path tmp = Paths.get(RUNTIME_ENV_FILE + ".tmp");
                Path dst = Paths.get(RUNTIME_ENV_FILE);
                Files.writeString(tmp, content, StandardCharsets.UTF_8);
                try {
                    Os.chmod(tmp.toString(), 0644);
                } catch (Exception ignored) {
                }
                Files.move(tmp, dst, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
            } catch (Exception e) {
                logWarn("Failed writing " + RUNTIME_ENV_FILE, e);
            }
        }
    }

    private static void updateConfigBrightnessAndPrimary() {
        String mode;
        String targetMode;
        String freq;
        String primary;
        int brightness;
        synchronized (STATE_LOCK) {
            mode = sMode;
            targetMode = sTargetMode;
            freq = sFreq;
            primary = sPrimaryPref;
            brightness = sExtBrightness;
        }
        synchronized (FILE_IO_LOCK) {
            try {
                // Preserve MODE/TARGET_MODE/FREQ from existing config on disk if daemon updated them more recently
                Path cfg = Paths.get(CFG_FILE);
                if (Files.isRegularFile(cfg)) {
                    for (String raw : Files.readAllLines(cfg, StandardCharsets.UTF_8)) {
                        int eq = raw.indexOf('=');
                        if (eq <= 0) continue;
                        String k = raw.substring(0, eq).trim();
                        String v = raw.substring(eq + 1).trim();
                        if ("MODE".equals(k) && isValidMode(v)) mode = v;
                        else if ("TARGET_MODE".equals(k) && !v.isEmpty()) targetMode = v;
                        else if ("FREQ".equals(k) && isValidFreq(v)) freq = v;
                    }
                }
                if (targetMode == null || targetMode.isEmpty()) {
                    targetMode = "auto";
                }
                String content = "MODE=" + mode + "\n"
                        + "TARGET_MODE=" + targetMode + "\n"
                        + "FREQ=" + freq + "\n"
                        + "PRIMARY=" + primary + "\n"
                        + "EXT_BRIGHTNESS=" + brightness + "\n";
                Path tmp = Paths.get(CFG_FILE + ".tmp");
                Files.writeString(tmp, content, StandardCharsets.UTF_8);
                try {
                    Os.chmod(tmp.toString(), 0644);
                } catch (Exception ignored) {
                }
                Files.move(tmp, cfg, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
            } catch (Exception e) {
                logWarn("Failed persisting config", e);
            }
        }
    }

    private static void patchAppStateFile() {
        File stateFile = new File(STATE_FILE);
        File appFilesDir = new File(APP_FILES_DIR);
        if (!appFilesDir.isDirectory() || !stateFile.isFile()) {
            return;
        }
        String primary;
        int primaryDisplayId;
        int extBrightness;
        String backend;
        boolean linuxFg;
        synchronized (STATE_LOCK) {
            primary = sPrimaryPref;
            primaryDisplayId = sPrimaryDisplayId;
            extBrightness = sExtBrightness;
            backend = sExtBrightnessBackend;
            linuxFg = sLinuxForeground;
        }
        synchronized (FILE_IO_LOCK) {
            try {
                if (!stateFile.isFile()) {
                    return;
                }
                Map<String, String> kv = new LinkedHashMap<>();
                for (String line : Files.readAllLines(stateFile.toPath(), StandardCharsets.UTF_8)) {
                    int eq = line.indexOf('=');
                    if (eq > 0) {
                        kv.put(line.substring(0, eq).trim(), line.substring(eq + 1).trim());
                    }
                }
                boolean desktopActive = sDesktopCtrl != null && sDesktopCtrl.isActive();
                String desktopSource = sDesktopCtrl != null
                        ? sDesktopCtrl.getSource()
                        : DesktopWindowingController.SOURCE_BOOT_DEFAULT;
                kv.put("primary", primary);
                kv.put("primary_display_id", String.valueOf(primaryDisplayId));
                kv.put("ext_brightness", String.valueOf(extBrightness));
                kv.put("ext_brightness_backend", backend);
                kv.put("linux_foreground", linuxFg ? "1" : "0");
                kv.put("desktop_windowing", desktopActive ? "1" : "0");
                kv.put("desktop_source", desktopSource);
                kv.put("ts", String.valueOf(System.currentTimeMillis() / 1000L));

                StringBuilder sb = new StringBuilder();
                for (Map.Entry<String, String> e : kv.entrySet()) {
                    sb.append(e.getKey()).append('=').append(e.getValue()).append('\n');
                }

                Path tmp = Paths.get(STATE_FILE + ".helper.tmp");
                Files.writeString(tmp, sb.toString(), StandardCharsets.UTF_8);
                // Keep 0640 root:system so platform-signed MojitoExtDisplay (uid/gid 1000) & mojito_sysctrl
                // can read ipc/state without triggering relabelfrom (parent dir already has mojito_extdisplay_data_file).
                Os.chown(tmp.toString(), 0, 1000);
                Os.chmod(tmp.toString(), 0640);
                Files.move(tmp, stateFile.toPath(),
                        StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
            } catch (Throwable t) {
                logWarn("Failed patching app state file", t);
            }
        }
    }

    // ---- DDC/CI + HWC Dim Engine ----

    private static void refreshDdcProbe() {
        boolean ddcOk = sDdcProbe.probe();
        synchronized (STATE_LOCK) {
            sExtBrightnessBackend = ddcOk ? "ddc" : "hwc";
        }
    }

    private static void applyExternalBrightnessLocked() {
        if (!sConnected || sExtDisplayId <= 0
                || "disabled".equals(sMode) || "mirror".equals(sMode)) {
            sDimEngine.teardown();
            return;
        }
        if (sDdcProbe.isAvailable()) {
            if (sDdcProbe.setBrightnessPercent(sExtBrightness)) {
                sExtBrightnessBackend = "ddc";
                sDimEngine.teardown();
                return;
            }
            sExtBrightnessBackend = "hwc";
        }
        // Only apply HWC dim layer on non-zero external layerStack so Display 0 is never dimmed.
        if (sExtLayerStack > 0 && sExtWidth > 0 && sExtHeight > 0) {
            sDimEngine.apply(sExtLayerStack, sExtWidth, sExtHeight, sExtBrightness);
        } else {
            sDimEngine.teardown();
        }
    }

    private static boolean isDisplay0Locked() {
        synchronized (STATE_LOCK) {
            return sInternalOff || (sConnected && "external_only".equals(sMode));
        }
    }

    private static IContentProvider acquireSettingsProviderLocked() {
        if (sSettingsProvider != null) {
            IBinder b = sSettingsProvider.asBinder();
            if (b != null && b.isBinderAlive()) {
                return sSettingsProvider;
            }
            sSettingsProvider = null;
        }
        try {
            IActivityManager am = sActivityManager != null
                    ? sActivityManager : ActivityManager.getService();
            if (am == null) return null;
            ContentProviderHolder holder = am.getContentProviderExternal(
                    Settings.AUTHORITY, UserHandle.USER_SYSTEM, sSettingsProviderToken, "*cmd*");
            if (holder != null && holder.provider != null) {
                sSettingsProvider = holder.provider;
                return sSettingsProvider;
            }
        } catch (Throwable t) {
            logWarn("Failed acquiring external settings provider", t);
        }
        return null;
    }

    private static void releaseSettingsProvider() {
        synchronized (SETTINGS_PROVIDER_LOCK) {
            if (sSettingsProvider != null) {
                sSettingsProvider = null;
                try {
                    IActivityManager am = sActivityManager != null
                            ? sActivityManager : ActivityManager.getService();
                    if (am != null) {
                        am.removeContentProviderExternal(
                                Settings.AUTHORITY, sSettingsProviderToken);
                    }
                } catch (Throwable ignored) {
                }
            }
        }
    }

    private static AttributionSource createRootAttributionSource() {
        return new AttributionSource(Process.myUid(), "root", null);
    }

    private static String getGlobalSettingString(String key) {
        synchronized (SETTINGS_PROVIDER_LOCK) {
            for (int attempt = 0; attempt < 2; attempt++) {
                IContentProvider provider = acquireSettingsProviderLocked();
                if (provider == null) return null;
                try {
                    Bundle arg = new Bundle();
                    arg.putInt(Settings.CALL_METHOD_USER_KEY, UserHandle.USER_SYSTEM);
                    Bundle res = provider.call(
                            createRootAttributionSource(),
                            Settings.AUTHORITY,
                            Settings.CALL_METHOD_GET_GLOBAL,
                            key,
                            arg);
                    return res != null ? res.getPairValue() : null;
                } catch (DeadObjectException dead) {
                    sSettingsProvider = null;
                } catch (Throwable t) {
                    logWarn("Failed reading Settings.Global." + key, t);
                    return null;
                }
            }
        }
        return null;
    }

    private static int getGlobalSettingInt(String key, int defVal) {
        String raw = getGlobalSettingString(key);
        if (raw == null || raw.isEmpty()) return defVal;
        try {
            return Integer.parseInt(raw.trim());
        } catch (NumberFormatException ignored) {
            return defVal;
        }
    }

    private static boolean putGlobalSettingString(String key, String value) {
        synchronized (SETTINGS_PROVIDER_LOCK) {
            for (int attempt = 0; attempt < 2; attempt++) {
                IContentProvider provider = acquireSettingsProviderLocked();
                if (provider == null) return false;
                try {
                    Bundle arg = new Bundle();
                    arg.putString(Settings.NameValueTable.VALUE, value);
                    arg.putInt(Settings.CALL_METHOD_USER_KEY, UserHandle.USER_SYSTEM);
                    provider.call(
                            createRootAttributionSource(),
                            Settings.AUTHORITY,
                            Settings.CALL_METHOD_PUT_GLOBAL,
                            key,
                            arg);
                    return true;
                } catch (DeadObjectException dead) {
                    sSettingsProvider = null;
                } catch (Throwable t) {
                    logWarn("Failed writing Settings.Global." + key, t);
                    return false;
                }
            }
        }
        return false;
    }

    private static boolean putGlobalSettingInt(String key, int value) {
        return putGlobalSettingString(key, String.valueOf(value));
    }

    private static void publishGlobalBrightnessNow(int brightness) {
        try {
            int cur = getGlobalSettingInt(GLOBAL_EXT_BRIGHTNESS, -1);
            if (cur != brightness) {
                putGlobalSettingInt(GLOBAL_EXT_BRIGHTNESS, brightness);
            }
        } catch (Throwable t) {
            logWarn("Failed writing " + GLOBAL_EXT_BRIGHTNESS, t);
        }
    }

    private static void publishGlobalStateContractLocked(boolean connected, int extId,
            String mode, String primaryPref, boolean internalOff) {
        try {
            final String gMode = (connected && extId > 0) ? (mode != null ? mode : "") : "";
            final int gExtId = (connected && extId > 0) ? extId : -1;
            final String gPrimary = ("external".equals(primaryPref)) ? "external" : "internal";
            final int gD0Locked = (connected && extId > 0 && internalOff && "external_only".equals(mode)) ? 1 : 0;
            final int gShowSysUi = (connected && extId > 0
                    && ("external_only".equals(mode)
                    || ("extend".equals(mode) && "external".equals(primaryPref)))) ? 1 : 0;
            putGlobalSettingString(GLOBAL_EXT_MODE, gMode);
            putGlobalSettingInt(GLOBAL_EXT_ID, gExtId);
            putGlobalSettingString(GLOBAL_EXT_PRIMARY, gPrimary);
            putGlobalSettingInt(GLOBAL_EXT_SHOW_SYSUI, gShowSysUi);
            putGlobalSettingInt(GLOBAL_EXT_D0_LOCKED, gD0Locked);
        } catch (Throwable t) {
            logWarn("Failed publishing Settings.Global extdisplay contract", t);
        }
    }

    /**
     * Driven directly by DisplayManagerService's EVENT_DISPLAY_BRIGHTNESS_CHANGED callback
     * (display_service, zero content_service dependency / zero SELinux change). DMS emits this
     * synchronously for ALL 3 Android brightness sources (PhoneWindowManager ±5 keys, SystemUI
     * QS slider, and Android Settings slider), and getBrightnessByUnit returns DMS's live
     * in-memory mojito_ext_brightness percentage with zero async SettingsProvider race.
     */
    private static void onExternalDisplayBrightnessChangedEvent(int eventDisplayId) {
        try {
            int raw = -1;
            if (sDisplayManager != null) {
                try {
                    float pct = sDisplayManager.getBrightnessByUnit(
                            eventDisplayId, DisplayManager.BRIGHTNESS_UNIT_PERCENTAGE);
                    if (!Float.isNaN(pct) && pct >= 0f && pct <= 100f) {
                        raw = Math.round(pct);
                    }
                } catch (Throwable ignored) {
                }
            }
            if (raw < 0) {
                raw = getGlobalSettingInt(GLOBAL_EXT_BRIGHTNESS, -1);
            }
            if (raw < 0) return;
            int observed = clampBrightness(raw);
            int prev;
            boolean connected;
            synchronized (STATE_LOCK) {
                prev = sExtBrightness;
                connected = sConnected;
            }
            if (observed == prev) {
                return;
            }
            int delta = observed - prev;
            long now = SystemClock.uptimeMillis();
            boolean isExactKeyStep = Math.abs(delta) == BRIGHTNESS_KEY_STEP;
            if (!isExactKeyStep) {
                sLastGlobalNonStepMs = now;
            }
            // Show external OSD for PhoneWindowManager brightness key steps (±5),
            // while avoiding overlapping OSD popups during Android QS/Settings slider drags
            // or when Linux KDE renders its own OSD.
            boolean showOsd = connected
                    && isExactKeyStep
                    && (now - sLastGlobalNonStepMs) > 800L
                    && !isLinuxForegroundNow()
                    && !hasSystemUiBrightnessDialogOnD0();
            setExternalBrightnessInternal(observed, showOsd, "global_observer", false);
        } catch (Throwable t) {
            logWarn("Failed handling external display brightness event", t);
        }
    }

    private static void scheduleFastStatePatch() {
        synchronized (PERSIST_LOCK) {
            if (sPendingFastStatePatch != null) {
                sPendingFastStatePatch.cancel(false);
            }
            sPendingFastStatePatch = sScheduler.schedule(() -> {
                writeRuntimeEnvAtomic();
                patchAppStateFile();
            }, 35L, TimeUnit.MILLISECONDS);
        }
    }

    private static JSONObject setExternalBrightness(int value, boolean showOsd, String source)
            throws JSONException {
        return setExternalBrightnessInternal(value, showOsd, source, true);
    }

    private static JSONObject setExternalBrightnessInternal(
            int value, boolean showOsd, String source, boolean writeBackGlobal)
            throws JSONException {
        int clamped = clampBrightness(value);
        int extId;
        String extName;
        String backend;
        boolean connected;
        synchronized (STATE_LOCK) {
            sExtBrightness = clamped;
            if (sConnected && sExtDisplayId <= 0) {
                refreshExternalDisplayInfoLocked();
            }
            applyExternalBrightnessLocked();
            extId = sExtDisplayId;
            extName = sExtName;
            backend = sExtBrightnessBackend;
            connected = sConnected;
        }
        if (writeBackGlobal) {
            publishGlobalBrightnessNow(clamped);
        }
        if ("global_observer".equals(source)) {
            scheduleFastStatePatch();
        } else {
            writeRuntimeEnvAtomic();
            patchAppStateFile();
        }
        schedulePersist();

        if (showOsd && connected && extId > 0 && !isLinuxForegroundNow()) {
            sendShowOsdBroadcast("brightness", extId, clamped, false, "external", extName, backend);
        }
        return buildBrightnessJson();
    }

    private static JSONObject stepExternalBrightness(int delta, boolean showOsd, String source)
            throws JSONException {
        int target;
        synchronized (STATE_LOCK) {
            target = clampBrightness(sExtBrightness + delta);
        }
        return setExternalBrightness(target, showOsd, source);
    }

    // ---- Built-in LCD Brightness Helper (for optional int_brightness slider drags) ----

    private static int getInternalBrightnessUnitPercent() {
        try {
            if (sDisplayManager != null) {
                float pct = sDisplayManager.getBrightnessByUnit(
                        Display.DEFAULT_DISPLAY, DisplayManager.BRIGHTNESS_UNIT_PERCENTAGE);
                if (!Float.isNaN(pct) && pct >= 0f && pct <= 100f) {
                    return Math.max(1, Math.min(MAX_BRIGHTNESS, Math.round(pct)));
                }
                return linearToInternalPercent(sDisplayManager.getBrightness(Display.DEFAULT_DISPLAY));
            }
        } catch (Throwable ignored) {
        }
        return 50;
    }

    private static boolean setInternalBrightnessUnitPercent(int percent) {
        if (isDisplay0Locked()) {
            return false;
        }
        try {
            if (sDisplayManager == null) return false;
            int clamped = Math.max(1, Math.min(MAX_BRIGHTNESS, percent));
            try {
                sDisplayManager.setBrightnessByUnit(
                        Display.DEFAULT_DISPLAY, (float) clamped, DisplayManager.BRIGHTNESS_UNIT_PERCENTAGE);
                return true;
            } catch (Throwable ignored) {
                return setInternalBrightnessPercent(clamped);
            }
        } catch (Throwable t) {
            logWarn("Failed setting internal brightness unit percent", t);
            return false;
        }
    }

    private static int linearToInternalPercent(float linear) {
        try {
            if (Float.isNaN(linear) || linear < 0f) return 50;
            DisplayInfo info = sDisplayManager != null
                    ? sDisplayManager.getDisplayInfo(Display.DEFAULT_DISPLAY) : null;
            float minB = (info != null && info.brightnessMinimum >= 0f) ? info.brightnessMinimum : 0.015f;
            float maxB = (info != null && info.brightnessMaximum > minB) ? info.brightnessMaximum : 1.0f;
            double norm = Math.max(0.0, Math.min(1.0, (linear - minB) / (maxB - minB)));
            int pct = (int) Math.round(Math.sqrt(norm) * 100.0);
            return Math.max(1, Math.min(MAX_BRIGHTNESS, pct));
        } catch (Throwable t) {
            return 50;
        }
    }

    private static int getInternalBrightnessPercent() {
        try {
            if (sDisplayManager == null) return 50;
            return clampBrightness(linearToInternalPercent(
                    sDisplayManager.getBrightness(Display.DEFAULT_DISPLAY)));
        } catch (Throwable t) {
            return 50;
        }
    }

    private static boolean setInternalBrightnessPercent(int percent) {
        if (isDisplay0Locked()) {
            return false;
        }
        try {
            if (sDisplayManager == null) return false;
            int clamped = clampBrightness(percent);
            DisplayInfo info = sDisplayManager.getDisplayInfo(Display.DEFAULT_DISPLAY);
            float minB = (info != null && info.brightnessMinimum >= 0f) ? info.brightnessMinimum : 0.015f;
            float maxB = (info != null && info.brightnessMaximum > minB) ? info.brightnessMaximum : 1.0f;
            double norm = clamped / 100.0;
            float linear = (float) (minB + (maxB - minB) * (norm * norm));
            linear = Math.max(minB, Math.min(maxB, linear));
            sDisplayManager.setBrightness(Display.DEFAULT_DISPLAY, linear);
            return true;
        } catch (Throwable t) {
            logWarn("Failed setting internal brightness", t);
            return false;
        }
    }

    // ---- Display Discovery & Callback ----

    private static void registerDisplayCallback() {
        if (sDisplayManager == null) return;
        try {
            try {
                sLastKnownD0Brightness = sDisplayManager.getBrightness(Display.DEFAULT_DISPLAY);
                sPrevKnownD0Brightness = sLastKnownD0Brightness;
                int curPct = getInternalBrightnessUnitPercent();
                sLastKnownD0Pct = curPct;
                sPrevKnownD0Pct = curPct;
            } catch (Throwable ignored) {
            }
            IDisplayManagerCallback cb = new IDisplayManagerCallback.Stub() {
                @Override
                public void onDisplayEvent(int displayId, int event) {
                    if (displayId == Display.DEFAULT_DISPLAY) {
                        if (event == DisplayManagerGlobal.EVENT_DISPLAY_BRIGHTNESS_CHANGED) {
                            if (isDisplay0Locked()) {
                                sWorkPool.execute(() -> onExternalDisplayBrightnessChangedEvent(
                                        Display.DEFAULT_DISPLAY));
                            } else {
                                sWorkPool.execute(Main::onD0BrightnessChangedEvent);
                            }
                        }
                        return;
                    }
                    if (event == DisplayManagerGlobal.EVENT_DISPLAY_BRIGHTNESS_CHANGED) {
                        final int extEventDispId = displayId;
                        sWorkPool.execute(() -> onExternalDisplayBrightnessChangedEvent(extEventDispId));
                        return;
                    }
                    if (event == DisplayManagerGlobal.EVENT_DISPLAY_ADDED
                            || event == DisplayManagerGlobal.EVENT_DISPLAY_BASIC_CHANGED
                            || event == DisplayManagerGlobal.EVENT_DISPLAY_CONNECTED
                            || event == DisplayManagerGlobal.EVENT_DISPLAY_STATE_CHANGED
                            || event == DisplayManagerGlobal.EVENT_DISPLAY_REMOVED
                            || event == DisplayManagerGlobal.EVENT_DISPLAY_DISCONNECTED) {
                        sWorkPool.execute(() -> onExternalDisplayEvent(displayId, event));
                    }
                }

                @Override
                public void onTopologyChanged(DisplayTopology topology) {
                    if (topology == null) return;
                    int pid = topology.getPrimaryDisplayId();
                    if (pid < 0) pid = Display.DEFAULT_DISPLAY;
                    boolean changed;
                    int desiredPrimary;
                    boolean shouldReassert;
                    String primaryPref;
                    String mode;
                    int extId;
                    boolean connected;
                    synchronized (STATE_LOCK) {
                        changed = (sPrimaryDisplayId != pid);
                        sPrimaryDisplayId = pid;
                        primaryPref = sPrimaryPref;
                        mode = sMode;
                        extId = sExtDisplayId;
                        connected = sConnected;
                    }
                    desiredPrimary = PrimaryDisplayController.computeDesiredPrimary(
                            primaryPref, mode, extId, connected);
                    shouldReassert = desiredPrimary > Display.DEFAULT_DISPLAY
                            && pid != desiredPrimary
                            && topology.allNodesIdMap().containsKey(desiredPrimary);
                    if (changed) {
                        writeRuntimeEnvAtomic();
                    }
                    if (shouldReassert) {
                        long now = SystemClock.uptimeMillis();
                        if (now - sLastTopologyReassertMs >= 500L) {
                            sLastTopologyReassertMs = now;
                            synchronized (PERSIST_LOCK) {
                                if (sPendingTopologyReassert != null) {
                                    sPendingTopologyReassert.cancel(false);
                                }
                                sPendingTopologyReassert = sScheduler.schedule(() -> {
                                    reconcileLiveDisplayState(false);
                                    writeRuntimeEnvAtomic();
                                }, 150L, TimeUnit.MILLISECONDS);
                            }
                        }
                    }
                }

                @Override
                public void onDisplaySnapshot(int[] displayIds, int[] displayStates) {
                }
            };
            long mask = DisplayManagerGlobal.INTERNAL_EVENT_FLAG_DISPLAY_ADDED
                    | DisplayManagerGlobal.INTERNAL_EVENT_FLAG_DISPLAY_BASIC_CHANGED
                    | DisplayManagerGlobal.INTERNAL_EVENT_FLAG_DISPLAY_REMOVED
                    | DisplayManagerGlobal.INTERNAL_EVENT_FLAG_DISPLAY_BRIGHTNESS_CHANGED
                    | DisplayManagerGlobal.INTERNAL_EVENT_FLAG_DISPLAY_CONNECTION_CHANGED
                    | DisplayManagerGlobal.INTERNAL_EVENT_FLAG_DISPLAY_STATE
                    | DisplayManagerGlobal.INTERNAL_EVENT_FLAG_TOPOLOGY_UPDATED;
            sDisplayManager.registerCallbackWithEventMask(cb, mask);
        } catch (Throwable t) {
            logWarn("Failed registering IDisplayManagerCallback", t);
        }
    }

    private static void onD0BrightnessChangedEvent() {
        if (isDisplay0Locked()) {
            return;
        }
        try {
            if (sDisplayManager == null) return;
            float cur = sDisplayManager.getBrightness(Display.DEFAULT_DISPLAY);
            if (Float.isNaN(cur) || cur < 0f) return;
            int curPct = getInternalBrightnessUnitPercent();
            long now = SystemClock.uptimeMillis();
            if (now <= sIgnoreD0ChangeUntilMs) {
                sLastKnownD0Brightness = cur;
                sLastKnownD0Pct = curPct;
                return;
            }
            if (Float.isNaN(sLastKnownD0Brightness)) {
                sLastKnownD0Brightness = cur;
                sPrevKnownD0Brightness = cur;
                sLastKnownD0Pct = curPct;
                sPrevKnownD0Pct = curPct;
            } else if (Math.abs(cur - sLastKnownD0Brightness) > 0.001f) {
                sPrevKnownD0Brightness = sLastKnownD0Brightness;
                sLastKnownD0Brightness = cur;
                sPrevKnownD0Pct = sLastKnownD0Pct > 0 ? sLastKnownD0Pct : curPct;
                sLastKnownD0Pct = curPct;
                sLastD0BrightnessChangeMs = now;
            }
        } catch (Throwable ignored) {
        }
    }

    private static void registerTaskStackObserver() {
        try {
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm == null) return;
            // Seed initial real focused display & Linux focus state
            try {
                ActivityTaskManager.RootTaskInfo rti = atm.getFocusedRootTaskInfo();
                if (rti != null && rti.displayId >= 0 && !isBrightnessDialogComponent(rti.topActivity)) {
                    sLastRealFocusedDisplayId = rti.displayId;
                    sLastRealFocusedIsLinux = rti.visible
                            && rti.getWindowingMode() != WindowConfiguration.WINDOWING_MODE_PINNED
                            && isLinuxDisplayComponent(rti.topActivity);
                }
            } catch (Throwable ignored) {
            }
            TaskStackListener listener = new TaskStackListener() {
                private void refreshRealFocus() {
                    try {
                        ActivityTaskManager.RootTaskInfo rti = atm.getFocusedRootTaskInfo();
                        if (rti != null && rti.displayId >= 0
                                && !isBrightnessDialogComponent(rti.topActivity)) {
                            sLastRealFocusedDisplayId = rti.displayId;
                            sLastRealFocusedIsLinux = rti.visible
                                    && rti.getWindowingMode() != WindowConfiguration.WINDOWING_MODE_PINNED
                                    && isLinuxDisplayComponent(rti.topActivity);
                        }
                    } catch (Throwable ignored) {
                    }
                }

                @Override
                public void onTaskMovedToFront(ActivityManager.RunningTaskInfo taskInfo) {
                    if (taskInfo != null && taskInfo.displayId >= 0
                            && !isBrightnessDialogComponent(taskInfo.topActivity)) {
                        sLastRealFocusedDisplayId = taskInfo.displayId;
                        sLastRealFocusedIsLinux = taskInfo.isVisible()
                                && taskInfo.getWindowingMode() != WindowConfiguration.WINDOWING_MODE_PINNED
                                && isLinuxDisplayComponent(taskInfo.topActivity);
                    }
                }

                @Override
                public void onTaskFocusChanged(int taskId, boolean focused) {
                    if (focused) {
                        refreshRealFocus();
                    }
                }
            };
            atm.registerTaskStackListener(listener);
        } catch (Throwable t) {
            logWarn("Failed registering TaskStackListener", t);
        }
    }

    private static void onExternalDisplayEvent(int displayId, int event) {
        if (event == DisplayManagerGlobal.EVENT_DISPLAY_REMOVED
                || event == DisplayManagerGlobal.EVENT_DISPLAY_DISCONNECTED) {
            boolean wasOurExt;
            String primaryPrefNow;
            synchronized (STATE_LOCK) {
                wasOurExt = (displayId == sExtDisplayId);
                primaryPrefNow = sPrimaryPref;
                if (wasOurExt) {
                    sConnected = false;
                    sInternalOff = false;
                    sExtDisplayId = -1;
                    sExtLayerStack = -1;
                    sExtWidth = 0;
                    sExtHeight = 0;
                    sDimEngine.teardown();
                }
            }
            if (wasOurExt) {
                String modeNow;
                publishGlobalStateContractLocked(false, -1, "", primaryPrefNow, false);
                sPrimaryCtrl.resetToDefault(sDisplayManager);
                synchronized (STATE_LOCK) {
                    sPrimaryDisplayId = sPrimaryCtrl.getLivePrimaryDisplayId(sDisplayManager);
                    modeNow = sMode;
                }
                if (sDesktopCtrl != null) {
                    sDesktopCtrl.onExternalDisplayState(false, modeNow, -1, false);
                }
                sendHideOsdBroadcast();
                writeRuntimeEnvAtomic();
                logInfo("External display " + displayId + " removed -> tore down dim layer, cleared D0 lock & reset primary");
            }
            return;
        }

        if (event == DisplayManagerGlobal.EVENT_DISPLAY_ADDED
                || (event == DisplayManagerGlobal.EVENT_DISPLAY_STATE_CHANGED && sDdcProbe.isRecoverable())) {
            refreshDdcProbe();
        }
        reconcileLiveDisplayState(false);
        if (sDesktopCtrl != null) {
            boolean connNow;
            String modeNow;
            int extIdNow;
            boolean intOffNow;
            synchronized (STATE_LOCK) {
                connNow = sConnected;
                modeNow = sMode;
                extIdNow = sExtDisplayId;
                intOffNow = sInternalOff;
            }
            sDesktopCtrl.onExternalDisplayState(connNow, modeNow, extIdNow, intOffNow);
        }
        writeRuntimeEnvAtomic();
    }

    private static void refreshExternalDisplayInfoLocked() {
        if (sDisplayManager == null) return;
        try {
            int[] ids = sDisplayManager.getDisplayIds(true);
            int foundId = -1;
            DisplayInfo foundInfo = null;
            if (ids != null) {
                for (int id : ids) {
                    if (id == Display.DEFAULT_DISPLAY) continue;
                    DisplayInfo info = sDisplayManager.getDisplayInfo(id);
                    if (info != null && info.type == Display.TYPE_EXTERNAL) {
                        foundId = id;
                        foundInfo = info;
                    }
                }
            }
            if (foundId > 0 && foundInfo != null) {
                sConnected = true;
                sExtDisplayId = foundId;
                sExtLayerStack = foundInfo.layerStack;
                sExtWidth = foundInfo.logicalWidth > 0 ? foundInfo.logicalWidth : 2560;
                sExtHeight = foundInfo.logicalHeight > 0 ? foundInfo.logicalHeight : 1440;
                if (foundInfo.name != null && !foundInfo.name.isEmpty()) {
                    sExtName = foundInfo.name;
                }
            } else {
                sConnected = false;
                sExtDisplayId = -1;
                sExtLayerStack = -1;
                sExtWidth = 0;
                sExtHeight = 0;
            }
        } catch (Throwable t) {
            logWarn("Failed querying external display info", t);
        }
    }

    private static void reconcileLiveDisplayState(boolean moveFocusOnPrimary) {
        String primaryPref;
        String mode;
        int extId;
        boolean connected;
        synchronized (STATE_LOCK) {
            refreshExternalDisplayInfoLocked();
            applyExternalBrightnessLocked();
            primaryPref = sPrimaryPref;
            mode = sMode;
            extId = sExtDisplayId;
            connected = sConnected;
        }
        int livePrimary = sPrimaryCtrl.applyPrimary(
                sDisplayManager, primaryPref, mode, extId, connected, moveFocusOnPrimary);
        synchronized (STATE_LOCK) {
            sPrimaryDisplayId = livePrimary;
        }
    }

    // ---- FileObservers (0% idle CPU inotify) ----

    private static synchronized void ensureFileObservers() {
        File appFilesDir = new File(APP_FILES_DIR);
        if (sAppFilesObserver == null && appFilesDir.isDirectory()) {
            sAppFilesObserver = new FileObserver(appFilesDir,
                    FileObserver.CLOSE_WRITE | FileObserver.MOVED_TO) {
                @Override
                public void onEvent(int event, String path) {
                    if (BRIGHTNESS_CMD_NAME.equals(path)) {
                        sWorkPool.execute(Main::handleBrightnessCmdFile);
                    } else if (DESKTOP_CMD_NAME.equals(path)) {
                        sWorkPool.execute(Main::handleDesktopCmdFile);
                    }
                }
            };
            sAppFilesObserver.startWatching();
            logInfo("FileObserver active on " + APP_FILES_DIR);
        }
        if (sDesktopCtrl != null) {
            sDesktopCtrl.ensureTileSeeded();
        }

        File linuxRunDir = new File(LINUX_RUN_DIR);
        if (sLinuxRunObserver == null && linuxRunDir.isDirectory()) {
            sLinuxRunObserver = new FileObserver(linuxRunDir,
                    FileObserver.CLOSE_WRITE | FileObserver.MOVED_TO | FileObserver.CREATE) {
                @Override
                public void onEvent(int event, String path) {
                    if (LINUX_FG_NAME.equals(path)) {
                        sWorkPool.execute(Main::onLinuxForegroundFileChanged);
                    }
                }
            };
            sLinuxRunObserver.startWatching();
            logInfo("FileObserver active on " + LINUX_RUN_DIR);
        }
    }

    private static void handleBrightnessCmdFile() {
        Path p = Paths.get(APP_FILES_DIR, BRIGHTNESS_CMD_NAME);
        if (!Files.isRegularFile(p)) {
            return;
        }
        try {
            List<String> lines = Files.readAllLines(p, StandardCharsets.UTF_8);
            Integer extB = null;
            Integer intB = null;
            boolean showOsd = false;
            for (String raw : lines) {
                int eq = raw.indexOf('=');
                if (eq <= 0) continue;
                String k = raw.substring(0, eq).trim();
                String v = raw.substring(eq + 1).trim();
                if ("ext_brightness".equals(k)) {
                    extB = parseIntSafe(v, -1);
                } else if ("int_brightness".equals(k)) {
                    intB = parseIntSafe(v, -1);
                } else if ("show_osd".equals(k)) {
                    showOsd = "1".equals(v) || "true".equalsIgnoreCase(v);
                }
            }
            if (extB != null && extB >= 0) {
                setExternalBrightness(extB, showOsd, "ui");
            }
            if (intB != null && intB >= 0 && !isDisplay0Locked()) {
                setInternalBrightnessPercent(intB);
            }
        } catch (Throwable t) {
            logWarn("Failed processing brightness_cmd", t);
        }
    }

    private static void handleDesktopCmdFile() {
        Path p = Paths.get(APP_FILES_DIR, DESKTOP_CMD_NAME);
        if (!Files.isRegularFile(p) || sDesktopCtrl == null) {
            return;
        }
        try {
            List<String> lines = Files.readAllLines(p, StandardCharsets.UTF_8);
            String seq = "";
            Boolean enabled = null;
            String source = "ui";
            for (String raw : lines) {
                int eq = raw.indexOf('=');
                if (eq <= 0) continue;
                String k = raw.substring(0, eq).trim();
                String v = raw.substring(eq + 1).trim();
                if ("seq".equals(k)) {
                    seq = v;
                } else if ("enabled".equals(k)) {
                    if ("1".equals(v) || "true".equalsIgnoreCase(v)) {
                        enabled = Boolean.TRUE;
                    } else if ("0".equals(v) || "false".equalsIgnoreCase(v)) {
                        enabled = Boolean.FALSE;
                    }
                } else if ("source".equals(k) && !v.isEmpty()) {
                    source = v;
                }
            }
            if (!seq.isEmpty()) {
                synchronized (STATE_LOCK) {
                    if (seq.equals(sLastDesktopCmdSeq)) {
                        return;
                    }
                    sLastDesktopCmdSeq = seq;
                }
            }
            if (enabled != null) {
                sDesktopCtrl.setManualEnabled(enabled.booleanValue(), source);
            }
        } catch (Throwable t) {
            logWarn("Failed processing desktop_cmd", t);
        }
    }

    private static void onDesktopWindowingStateChanged(
            boolean active, String source, boolean broadcast) {
        writeRuntimeEnvAtomic();
        patchAppStateFile();
        if (broadcast) {
            sendDesktopModeChangedBroadcast(active, source);
        }
    }

    private static void readLinuxForegroundFile() {
        readLinuxForegroundFile(false);
    }

    private static void readLinuxForegroundFile(boolean force) {
        File f = new File(LINUX_FG_FILE);
        if (!f.isFile()) {
            return;
        }
        long mtime = f.lastModified();
        long ino = -1L;
        try {
            ino = Os.stat(LINUX_FG_FILE).st_ino;
        } catch (Exception ignored) {
        }
        synchronized (STATE_LOCK) {
            if (!force && mtime == sLinuxFgFileMtime && ino == sLinuxFgFileIno) {
                return;
            }
        }
        boolean fg = false;
        int dispId = -1;
        try {
            for (String raw : Files.readAllLines(f.toPath(), StandardCharsets.UTF_8)) {
                int eq = raw.indexOf('=');
                if (eq <= 0) continue;
                String k = raw.substring(0, eq).trim();
                String v = raw.substring(eq + 1).trim();
                if ("foreground".equals(k)) {
                    fg = "1".equals(v) || "true".equalsIgnoreCase(v);
                } else if ("display_id".equals(k)) {
                    dispId = parseIntSafe(v, -1);
                }
            }
        } catch (Exception ignored) {
            return;
        }
        synchronized (STATE_LOCK) {
            sLinuxFgFileMtime = mtime;
            sLinuxFgFileIno = ino;
            sLinuxForeground = fg;
            sLinuxDisplayId = dispId;
        }
    }

    private static void onLinuxForegroundFileChanged() {
        boolean prevFg;
        synchronized (STATE_LOCK) {
            prevFg = sLinuxForeground;
        }
        readLinuxForegroundFile(true);
        boolean nowFg;
        synchronized (STATE_LOCK) {
            nowFg = sLinuxForeground;
        }
        if (nowFg) {
            sendHideOsdBroadcast();
        }
        if (prevFg != nowFg) {
            writeRuntimeEnvAtomic();
            patchAppStateFile();
        }
    }

    private static boolean isLinuxDisplayComponent(ComponentName cn) {
        return cn != null
                && TERMINAL_PKG.equals(cn.getPackageName())
                && DISPLAY_ACTIVITY_CLS.equals(cn.getClassName());
    }

    private static boolean isLinuxForegroundNow() {
        try {
            if (sKeyguard != null && sKeyguard.isKeyguardLocked()) {
                return false;
            }
        } catch (Throwable ignored) {
        }

        readLinuxForegroundFile();
        boolean fileFg;
        synchronized (STATE_LOCK) {
            fileFg = sLinuxForeground;
        }

        // Authoritative focus check: in extend mode (or when WinPActivity overlays Linux),
        // DisplayActivity may remain visible on another display while an Android app has focus,
        // or linux_foreground may be stale after a crash. Always trust the live focused root task
        // (ignoring transient SystemUI BrightnessDialog popups triggered by brightness keys).
        try {
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm != null) {
                ActivityTaskManager.RootTaskInfo rti = atm.getFocusedRootTaskInfo();
                if (rti != null && rti.topActivity != null) {
                    if (isBrightnessDialogComponent(rti.topActivity)) {
                        return sLastRealFocusedIsLinux || fileFg;
                    }
                    boolean focusedLinux = rti.visible
                            && rti.getWindowingMode() != WindowConfiguration.WINDOWING_MODE_PINNED
                            && isLinuxDisplayComponent(rti.topActivity);
                    sLastRealFocusedIsLinux = focusedLinux;
                    return focusedLinux;
                }
            }
        } catch (Throwable ignored) {
        }
        return fileFg;
    }

    // ---- Active Display Resolution (Focus + Pointer Cursor Tracking) ----

    private static final class InputFocusSnapshot {
        int focusedDisplayId = Display.INVALID_DISPLAY;
        int mouseDisplayId = Display.INVALID_DISPLAY;
    }

    private static InputFocusSnapshot queryInputFocusSnapshot() {
        InputFocusSnapshot snap = new InputFocusSnapshot();
        // Fast path: focused task display via IActivityTaskManager (<0.5ms)
        try {
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm != null) {
                ActivityTaskManager.RootTaskInfo rti = atm.getFocusedRootTaskInfo();
                if (rti != null && rti.displayId >= 0) {
                    snap.focusedDisplayId = rti.displayId;
                }
            }
        } catch (Throwable ignored) {
        }

        // In-process InputManagerService.dump() (~3ms, zero fork) for exact FocusedDisplayId
        // and PointerChoreographer MousePointerControllers Pointer Display ID.
        try {
            IBinder inputBinder = ServiceManager.getService(Context.INPUT_SERVICE);
            if (inputBinder != null) {
                ParcelFileDescriptor[] pipe = ParcelFileDescriptor.createPipe();
                final ParcelFileDescriptor readEnd = pipe[0];
                final ParcelFileDescriptor writeEnd = pipe[1];
                sWorkPool.execute(() -> {
                    try {
                        inputBinder.dump(writeEnd.getFileDescriptor(), new String[0]);
                    } catch (Throwable ignored) {
                    } finally {
                        try {
                            writeEnd.close();
                        } catch (IOException ignored) {
                        }
                    }
                });
                try (BufferedReader br = new BufferedReader(
                        new InputStreamReader(new FileInputStream(readEnd.getFileDescriptor()),
                                StandardCharsets.UTF_8))) {
                    String line;
                    boolean inMouseSection = false;
                    int curControllerDispId = Display.INVALID_DISPLAY;
                    int bestVisibleMouseDispId = Display.INVALID_DISPLAY;
                    while ((line = br.readLine()) != null) {
                        String t = line.trim();
                        if (t.startsWith("MousePointerControllers:")) {
                            inMouseSection = true;
                            curControllerDispId = Display.INVALID_DISPLAY;
                            continue;
                        }
                        if (inMouseSection && (t.startsWith("TouchPointerControllers:")
                                || t.startsWith("StylusPointerControllers:")
                                || t.startsWith("DisplayTopologyGraph:"))) {
                            inMouseSection = false;
                            curControllerDispId = Display.INVALID_DISPLAY;
                        }
                        if (inMouseSection && t.startsWith("Pointer Display ID:")) {
                            int id = parseIntSafe(t.substring("Pointer Display ID:".length()).trim(),
                                    Display.INVALID_DISPLAY);
                            if (id >= 0) {
                                curControllerDispId = id;
                                if (snap.mouseDisplayId < 0) {
                                    snap.mouseDisplayId = id;
                                }
                            }
                        } else if (inMouseSection && curControllerDispId >= 0
                                && (t.contains("Visible: true")
                                || t.contains("Fade: 1")
                                || t.contains("Alpha: 1"))) {
                            bestVisibleMouseDispId = curControllerDispId;
                        } else if (t.startsWith("FocusedDisplayId:")) {
                            int id = parseIntSafe(t.substring("FocusedDisplayId:".length()).trim(),
                                    Display.INVALID_DISPLAY);
                            if (id >= 0) {
                                snap.focusedDisplayId = id;
                            }
                        }
                    }
                    if (bestVisibleMouseDispId >= 0) {
                        snap.mouseDisplayId = bestVisibleMouseDispId;
                    }
                } finally {
                    try {
                        readEnd.close();
                    } catch (IOException ignored) {
                    }
                }
            }
        } catch (Throwable t) {
            logWarn("In-process input dump failed", t);
        }
        return snap;
    }

    private static int resolveActiveDisplayId(int extId) {
        return resolveActiveDisplayId(extId, false);
    }

    private static int resolveActiveDisplayId(int extId, boolean forBrightnessKey) {
        synchronized (STATE_LOCK) {
            if ("external_only".equals(sMode) || sInternalOff) {
                return extId > 0 ? extId : Display.DEFAULT_DISPLAY;
            }
        }

        // Ultra-fast Binder check (<0.5ms) BEFORE InputManagerService.dump() so a brightness key
        // never loses a race to PhoneWindowManager launching BrightnessDialog on Display 0!
        try {
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm != null) {
                ActivityTaskManager.RootTaskInfo rti = atm.getFocusedRootTaskInfo();
                if (rti != null && rti.displayId >= 0) {
                    if (forBrightnessKey && rti.displayId == Display.DEFAULT_DISPLAY
                            && isBrightnessDialogComponent(rti.topActivity)) {
                        // BrightnessDialog just stole focus onto Display 0 milliseconds before us;
                        // trust the last real (non-dialog) focused display!
                        int realDisp = sLastRealFocusedDisplayId;
                        if (realDisp == extId && extId > 0) {
                            synchronized (FOCUS_TRACK_LOCK) {
                                sLastFocusedDisplayId = extId;
                                sLastActiveDisplayId = extId;
                            }
                            return extId;
                        }
                    } else if (rti.displayId == extId && extId > 0) {
                        sLastRealFocusedDisplayId = extId;
                        synchronized (FOCUS_TRACK_LOCK) {
                            sLastFocusedDisplayId = extId;
                            sLastActiveDisplayId = extId;
                        }
                        return extId;
                    } else if (!isBrightnessDialogComponent(rti.topActivity)) {
                        sLastRealFocusedDisplayId = rti.displayId;
                    }
                }
            }
        } catch (Throwable ignored) {
        }

        InputFocusSnapshot snap = queryInputFocusSnapshot();
        synchronized (FOCUS_TRACK_LOCK) {
            boolean focusChanged = (snap.focusedDisplayId >= 0
                    && snap.focusedDisplayId != sLastFocusedDisplayId);
            boolean mouseChanged = (snap.mouseDisplayId >= 0
                    && snap.mouseDisplayId != sLastMouseDisplayId);

            if (snap.focusedDisplayId >= 0) {
                sLastFocusedDisplayId = snap.focusedDisplayId;
            }
            if (snap.mouseDisplayId >= 0) {
                sLastMouseDisplayId = snap.mouseDisplayId;
            }

            if (focusChanged && !mouseChanged) {
                sLastActiveDisplayId = snap.focusedDisplayId;
            } else if (mouseChanged && !focusChanged) {
                sLastActiveDisplayId = snap.mouseDisplayId;
            } else if (snap.focusedDisplayId >= 0) {
                sLastActiveDisplayId = snap.focusedDisplayId;
            } else if (snap.mouseDisplayId >= 0) {
                sLastActiveDisplayId = snap.mouseDisplayId;
            } else {
                synchronized (STATE_LOCK) {
                    sLastActiveDisplayId = sPrimaryDisplayId >= 0
                            ? sPrimaryDisplayId : Display.DEFAULT_DISPLAY;
                }
            }
            return sLastActiveDisplayId;
        }
    }

    // ---- Android Brightness & Volume Key Handling (Item 2 Backend) ----

    private static JSONObject handleAndroidKey(String key, String device) throws JSONException {
        JSONObject res = new JSONObject();
        res.put("ok", true);
        res.put("key", key);

        // Strict guard: NEVER interfere when Linux Desktop DisplayActivity is foreground!
        if (isLinuxForegroundNow()) {
            sendHideOsdBroadcast();
            res.put("handled", false);
            res.put("reason", "linux_foreground");
            return res;
        }

        boolean connected;
        int extId;
        String mode;
        boolean internalOff;
        String extName;
        String backend;
        synchronized (STATE_LOCK) {
            if (!sConnected || sExtDisplayId <= 0) {
                refreshExternalDisplayInfoLocked();
            }
            connected = sConnected;
            extId = sExtDisplayId;
            mode = sMode;
            internalOff = sInternalOff;
            extName = sExtName;
            backend = sExtBrightnessBackend;
        }

        if (!connected || extId <= 0 || "disabled".equals(mode) || "mirror".equals(mode)) {
            res.put("handled", false);
            res.put("reason", "external_not_active");
            return res;
        }

        boolean isBrightnessKey = "brightness_up".equals(key) || "brightness_down".equals(key);
        int activeDisplayId = (internalOff || "external_only".equals(mode))
                ? extId
                : resolveActiveDisplayId(extId, isBrightnessKey);

        long now = SystemClock.uptimeMillis();
        if (isBrightnessKey && activeDisplayId != extId && sExtBrightnessLatchDisplayId == extId
                && now <= sExtBrightnessLatchUntilMs) {
            // Protect multi-press brightness bursts on external display against transient
            // SystemUI BrightnessDialog focus-stealing onto Display 0.
            boolean dialogActive = hasSystemUiBrightnessDialogOnD0();
            String curD0Top = getTopNonDialogComponentOnD0();
            boolean samePreBurstD0 = (sPreBurstD0TopComponent != null
                    && sPreBurstD0TopComponent.equals(curD0Top));
            if (dialogActive || samePreBurstD0 || (now - sLastExtBrightnessKeyMs) <= 800L) {
                activeDisplayId = extId;
            }
        }

        res.put("activeDisplayId", activeDisplayId);
        res.put("extDisplayId", extId);

        if (activeDisplayId != extId) {
            res.put("handled", false);
            res.put("reason", "internal_display_active");
            return res;
        }

        if (isBrightnessKey) {
            // Snapshot true pre-burst D0 linear brightness. If PhoneWindowManager beat us by a
            // few milliseconds and already bumped D0 brightness, recover sPrevKnownD0Brightness
            // recorded by our IDisplayManagerCallback brightness listener!
            boolean startingNewBurst = Float.isNaN(sSavedD0Brightness)
                    || now > sExtBrightnessLatchUntilMs
                    || sExtBrightnessLatchDisplayId != extId;
            if (startingNewBurst) {
                try {
                    if ((now - sLastD0BrightnessChangeMs) <= 250L
                            && !Float.isNaN(sPrevKnownD0Brightness)
                            && sPrevKnownD0Brightness >= 0f) {
                        sSavedD0Brightness = sPrevKnownD0Brightness;
                    } else if (sDisplayManager != null) {
                        sSavedD0Brightness = sDisplayManager.getBrightness(Display.DEFAULT_DISPLAY);
                    }
                } catch (Throwable ignored) {
                }
                sPreBurstD0TopComponent = getTopNonDialogComponentOnD0();
            }
            sSavedD0BrightnessMs = now;
            sLastExtBrightnessKeyMs = now;
            sExtBrightnessLatchDisplayId = extId;
            sExtBrightnessLatchUntilMs = now + 2500L;

            int delta = "brightness_up".equals(key) ? BRIGHTNESS_KEY_STEP : -BRIGHTNESS_KEY_STEP;
            JSONObject bRes = stepExternalBrightness(delta, true, "hotkey");

            // Dismiss PhoneWindowManager's D0 BrightnessDialog, restore D0 backlight, and
            // return WM top focus cleanly to extId so multi-press never leaks to D0.
            scheduleD0BrightnessGuard(extId);

            res.put("handled", true);
            res.put("type", "brightness");
            res.put("brightness", bRes.optInt("brightness", sExtBrightness));
            res.put("backend", bRes.optString("backend", backend));
            return res;
        }

        if ("volume_up".equals(key) || "volume_down".equals(key) || "mute".equals(key)) {
            final int preVol;
            final int maxVol;
            final boolean preMuted;
            if (sAudioManager != null) {
                preVol = sAudioManager.getStreamVolume(AudioManager.STREAM_MUSIC);
                maxVol = Math.max(1, sAudioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC));
                preMuted = sAudioManager.isStreamMute(AudioManager.STREAM_MUSIC);
            } else {
                preVol = 0;
                maxVol = 15;
                preMuted = false;
            }

            final int finalExtId = extId;
            final String finalExtName = extName;
            final boolean finalInternalOff = internalOff;
            sScheduler.schedule(() -> {
                try {
                    if (isLinuxForegroundNow() || sAudioManager == null) {
                        return;
                    }
                    int curVol = sAudioManager.getStreamVolume(AudioManager.STREAM_MUSIC);
                    boolean curMuted = sAudioManager.isStreamMute(AudioManager.STREAM_MUSIC);

                    // If Display 0 is OFF (external_only) and Android did not adjust volume in
                    // response to the passive key press, apply volume cleanly without FLAG_SHOW_UI.
                    if (finalInternalOff && curVol == preVol && curMuted == preMuted) {
                        if ("volume_up".equals(key) && curVol < maxVol) {
                            sAudioManager.adjustStreamVolume(
                                    AudioManager.STREAM_MUSIC, AudioManager.ADJUST_RAISE, 0);
                        } else if ("volume_down".equals(key) && curVol > 0) {
                            sAudioManager.adjustStreamVolume(
                                    AudioManager.STREAM_MUSIC, AudioManager.ADJUST_LOWER, 0);
                        } else if ("mute".equals(key)) {
                            sAudioManager.adjustStreamVolume(
                                    AudioManager.STREAM_MUSIC, AudioManager.ADJUST_TOGGLE_MUTE, 0);
                        }
                        curVol = sAudioManager.getStreamVolume(AudioManager.STREAM_MUSIC);
                        curMuted = sAudioManager.isStreamMute(AudioManager.STREAM_MUSIC);
                    }

                    int volPct = (int) Math.round((curVol * 100.0) / maxVol);
                    volPct = Math.max(0, Math.min(100, volPct));
                    sendShowOsdBroadcast("volume", finalExtId, volPct, curMuted,
                            "external", finalExtName, null);
                } catch (Throwable t) {
                    logWarn("Failed dispatching volume OSD", t);
                }
            }, 40L, TimeUnit.MILLISECONDS);

            res.put("handled", true);
            res.put("type", "volume");
            return res;
        }

        res.put("handled", false);
        res.put("reason", "unknown_key");
        return res;
    }

    // ---- Linux Unlocked-Mode Brightness Key Handling (KDE ScreenBrightness D-Bus + D0 Guard) ----

    private static JSONObject handleLinuxUnlockedBrightness(
            String key, boolean small, int linuxDispIdParam, String device) throws JSONException {
        boolean isUp = "brightness_up".equals(key);
        boolean isDown = "brightness_down".equals(key);
        if (!isUp && !isDown) {
            JSONObject res = new JSONObject();
            res.put("ok", true);
            res.put("key", key);
            res.put("handled", false);
            res.put("reason", "unknown_key");
            return res;
        }

        // If Android actually has focus (e.g. extend mode multi-resume or stale linux_foreground),
        // seamlessly delegate to Android active-display brightness handling.
        if (!isLinuxForegroundNow()) {
            return handleAndroidKey(key, device);
        }

        sendHideOsdBroadcast();

        int extId;
        String mode;
        boolean internalOff;
        int cachedLinuxDispId;
        synchronized (STATE_LOCK) {
            if (!sConnected || sExtDisplayId <= 0) {
                refreshExternalDisplayInfoLocked();
            }
            extId = sExtDisplayId;
            mode = sMode;
            internalOff = sInternalOff;
            cachedLinuxDispId = sLinuxDisplayId;
        }

        int targetDisp = linuxDispIdParam >= 0 ? linuxDispIdParam : cachedLinuxDispId;
        if ((internalOff || "external_only".equals(mode)) && extId > 0) {
            // D2 invariant: in external_only, NEVER target Display 0 even if linux_foreground
            // still carries stale display_id=0 during Display 0 -> extId migration.
            targetDisp = extId;
        } else if (targetDisp < 0) {
            targetDisp = Display.DEFAULT_DISPLAY;
        }

        final int delta = (isUp ? 1 : -1) * (small ? 1 : BRIGHTNESS_KEY_STEP);
        final int stepAction = small ? (isUp ? 2 : 3) : (isUp ? 0 : 1);
        final long now = SystemClock.uptimeMillis();

        if (targetDisp > Display.DEFAULT_DISPLAY) {
            if (!internalOff && !"external_only".equals(mode)) {
                boolean startingNewBurst = Float.isNaN(sSavedD0Brightness)
                        || (now - sSavedD0BrightnessMs) > 2500L;
                if (startingNewBurst) {
                    try {
                        if ((now - sLastD0BrightnessChangeMs) <= 250L
                                && !Float.isNaN(sPrevKnownD0Brightness)
                                && sPrevKnownD0Brightness >= 0f) {
                            sSavedD0Brightness = sPrevKnownD0Brightness;
                        } else if (sDisplayManager != null) {
                            sSavedD0Brightness = sDisplayManager.getBrightness(Display.DEFAULT_DISPLAY);
                        }
                    } catch (Throwable ignored) {
                    }
                }
                sSavedD0BrightnessMs = now;
                scheduleLinuxD0DialogGuard(true);
            } else {
                scheduleLinuxD0DialogGuard(false);
            }

            sLinuxDbusExec.execute(() -> {
                if (!callKdeScreenBrightnessStep(stepAction)) {
                    try {
                        stepExternalBrightness(delta, false, "linux_unlocked_fallback");
                    } catch (Throwable t) {
                        logWarn("Linux unlocked fallback external brightness step failed", t);
                    }
                }
            });
        } else if (!isDisplay0Locked()) {
            // Linux running on Display 0 (unlocked): PhoneWindowManager also adjusts D0 brightness
            // and shows BrightnessDialog. Compute deterministic burst target from pre-PWM brightness
            // and apply via KDE BrightnessControl.setBrightness after 40ms so there is zero double-step
            // and native KDE Brightness OSD is shown instead of Android BrightnessDialog.
            final int targetPct;
            synchronized (LINUX_D0_LOCK) {
                if (now > sLinuxD0BurstUntilMs) {
                    int basePct;
                    if ((now - sLastD0BrightnessChangeMs) <= 250L && sPrevKnownD0Pct > 0) {
                        basePct = sPrevKnownD0Pct;
                    } else {
                        basePct = getInternalBrightnessUnitPercent();
                    }
                    sLinuxD0TargetPct = basePct;
                }
                sLinuxD0TargetPct = Math.max(1, Math.min(MAX_BRIGHTNESS, sLinuxD0TargetPct + delta));
                sLinuxD0BurstUntilMs = now + 1200L;
                targetPct = sLinuxD0TargetPct;
            }

            synchronized (PERSIST_LOCK) {
                if (sPendingLinuxD0Apply != null) {
                    sPendingLinuxD0Apply.cancel(false);
                }
                sPendingLinuxD0Apply = sScheduler.schedule(() -> sLinuxDbusExec.execute(() -> {
                    sIgnoreD0ChangeUntilMs = SystemClock.uptimeMillis() + 250L;
                    if (!callKdeScreenBrightnessSet(targetPct)) {
                        setInternalBrightnessUnitPercent(targetPct);
                    }
                }), 40L, TimeUnit.MILLISECONDS);
            }
            scheduleLinuxD0DialogGuard(false);
        }

        JSONObject res = new JSONObject();
        res.put("ok", true);
        res.put("key", key);
        res.put("handled", true);
        res.put("mode", "linux_unlocked");
        res.put("small", small);
        res.put("delta", delta);
        res.put("targetDisplayId", targetDisp);
        return res;
    }

    private static boolean callKdeScreenBrightnessStep(int stepAction) {
        return runLinuxSessionDbusSend(
                "--dest=org.kde.ScreenBrightness",
                "/org/kde/ScreenBrightness",
                "org.kde.ScreenBrightness.AdjustBrightnessStep",
                "uint32:" + stepAction,
                "uint32:0");
    }

    private static boolean callKdeScreenBrightnessSet(int percent) {
        return runLinuxSessionDbusSend(
                "--dest=org.kde.Solid.PowerManagement",
                "/org/kde/Solid/PowerManagement/Actions/BrightnessControl",
                "org.kde.Solid.PowerManagement.Actions.BrightnessControl.setBrightness",
                "int32:" + Math.max(1, Math.min(MAX_BRIGHTNESS, percent)));
    }

    private static boolean runLinuxSessionDbusSend(String... dbusArgs) {
        // Pure-native SELinux Enforcing invariant: mojito_extdisplay does NOT possess
        // sys_chroot or mojito_linux_rootfs_file permissions; never fork /system/bin/chroot
        // from extdisplay_helper. Return false so callers cleanly fall back to native
        // Android DisplayManager / HWC brightness control (synced with Linux via sysctrl).
        return false;
    }

    private static void runLinuxD0DialogGuardPass(boolean restoreD0Brightness) {
        try {
            if (restoreD0Brightness && !isDisplay0Locked()) {
                float saved = sSavedD0Brightness;
                if (!Float.isNaN(saved) && saved >= 0f && sDisplayManager != null) {
                    float cur = sDisplayManager.getBrightness(Display.DEFAULT_DISPLAY);
                    if (!Float.isNaN(cur) && Math.abs(cur - saved) > 0.001f) {
                        sIgnoreD0ChangeUntilMs = SystemClock.uptimeMillis() + 180L;
                        sDisplayManager.setBrightness(Display.DEFAULT_DISPLAY, saved);
                        sLastKnownD0Brightness = saved;
                    }
                }
            }
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm != null) {
                List<ActivityManager.RunningTaskInfo> tasks =
                        atm.getTasks(8, false, false, Display.DEFAULT_DISPLAY);
                if (tasks != null) {
                    for (ActivityManager.RunningTaskInfo t : tasks) {
                        if (t != null && isBrightnessDialogComponent(t.topActivity)) {
                            atm.removeTask(t.taskId);
                        }
                    }
                }
            }
            if (sActivityManager != null) {
                sActivityManager.closeSystemDialogs("mojito_linux_brightness");
            }
        } catch (Throwable ignored) {
        }
    }

    private static void scheduleLinuxD0DialogGuard(boolean restoreD0Brightness) {
        synchronized (PERSIST_LOCK) {
            if (sPendingD0RestoreFast != null) {
                sPendingD0RestoreFast.cancel(false);
            }
            if (sPendingD0RestoreLate != null) {
                sPendingD0RestoreLate.cancel(false);
            }
            sPendingD0RestoreFast = sScheduler.schedule(
                    () -> runLinuxD0DialogGuardPass(restoreD0Brightness), 60L, TimeUnit.MILLISECONDS);
            sPendingD0RestoreLate = sScheduler.schedule(
                    () -> runLinuxD0DialogGuardPass(restoreD0Brightness), 180L, TimeUnit.MILLISECONDS);
        }
    }

    private static boolean isBrightnessDialogComponent(ComponentName cn) {
        return cn != null
                && "com.android.systemui".equals(cn.getPackageName())
                && cn.getClassName() != null
                && cn.getClassName().contains("BrightnessDialog");
    }

    private static boolean hasSystemUiBrightnessDialogOnD0() {
        try {
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm == null) return false;
            List<ActivityManager.RunningTaskInfo> tasks =
                    atm.getTasks(6, false, false, Display.DEFAULT_DISPLAY);
            if (tasks == null) return false;
            for (ActivityManager.RunningTaskInfo t : tasks) {
                if (t != null && isBrightnessDialogComponent(t.topActivity)) {
                    return true;
                }
            }
        } catch (Throwable ignored) {
        }
        return false;
    }

    private static String getTopNonDialogComponentOnD0() {
        try {
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm == null) return null;
            List<ActivityManager.RunningTaskInfo> tasks =
                    atm.getTasks(6, false, false, Display.DEFAULT_DISPLAY);
            if (tasks == null) return null;
            for (ActivityManager.RunningTaskInfo t : tasks) {
                if (t == null || t.topActivity == null) continue;
                if (isBrightnessDialogComponent(t.topActivity)) continue;
                return t.topActivity.flattenToShortString();
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private static void runD0BrightnessGuardPass(int extId) {
        try {
            if (!isDisplay0Locked()) {
                float saved = sSavedD0Brightness;
                if (!Float.isNaN(saved) && saved >= 0f && sDisplayManager != null) {
                    float cur = sDisplayManager.getBrightness(Display.DEFAULT_DISPLAY);
                    if (!Float.isNaN(cur) && Math.abs(cur - saved) > 0.001f) {
                        sIgnoreD0ChangeUntilMs = SystemClock.uptimeMillis() + 180L;
                        sDisplayManager.setBrightness(Display.DEFAULT_DISPLAY, saved);
                        sLastKnownD0Brightness = saved;
                    }
                }
            }
            boolean removedDialog = false;
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm != null) {
                List<ActivityManager.RunningTaskInfo> tasks =
                        atm.getTasks(8, false, false, Display.DEFAULT_DISPLAY);
                if (tasks != null) {
                    for (ActivityManager.RunningTaskInfo t : tasks) {
                        if (t != null && isBrightnessDialogComponent(t.topActivity)) {
                            atm.removeTask(t.taskId);
                            removedDialog = true;
                        }
                    }
                }
                boolean restoreFocus;
                synchronized (STATE_LOCK) {
                    restoreFocus = sConnected && extId > 0
                            && (("extend".equals(sMode) && !sInternalOff)
                            || "external_only".equals(sMode));
                }
                if (restoreFocus && !isLinuxForegroundNow()) {
                    ActivityTaskManager.RootTaskInfo focused = atm.getFocusedRootTaskInfo();
                    int focusedDisp = focused != null ? focused.displayId : Display.INVALID_DISPLAY;
                    if (removedDialog || focusedDisp != extId) {
                        atm.focusTopTask(extId);
                        synchronized (FOCUS_TRACK_LOCK) {
                            sLastFocusedDisplayId = extId;
                            sLastActiveDisplayId = extId;
                        }
                    }
                }
            }
            if (sActivityManager != null) {
                sActivityManager.closeSystemDialogs("mojito_ext_brightness");
            }
        } catch (Throwable ignored) {
        }
    }

    private static void scheduleD0BrightnessGuard(int extId) {
        synchronized (PERSIST_LOCK) {
            if (sPendingD0RestoreFast != null) {
                sPendingD0RestoreFast.cancel(false);
            }
            if (sPendingD0RestoreLate != null) {
                sPendingD0RestoreLate.cancel(false);
            }
            sPendingD0RestoreFast = sScheduler.schedule(
                    () -> runD0BrightnessGuardPass(extId), 60L, TimeUnit.MILLISECONDS);
            sPendingD0RestoreLate = sScheduler.schedule(
                    () -> runD0BrightnessGuardPass(extId), 180L, TimeUnit.MILLISECONDS);
        }
    }

    // ---- Fast In-Process OSD Broadcasts to MojitoExtDisplay ----

    private static void sendShowOsdBroadcast(
            String type, int displayId, int value, boolean muted,
            String target, String label, String backend) {
        if (sActivityManager == null) return;
        try {
            Intent intent = new Intent(ACTION_SHOW_OSD);
            intent.setComponent(new ComponentName(APP_PKG, APP_RECEIVER_CLS));
            intent.addFlags(BROADCAST_FLAGS);
            intent.putExtra("type", type);
            intent.putExtra("display_id", displayId);
            intent.putExtra("value", value);
            intent.putExtra("muted", muted);
            if (target != null) intent.putExtra("target", target);
            if (label != null) intent.putExtra("label", label);
            if (backend != null) intent.putExtra("backend", backend);

            sActivityManager.broadcastIntentWithFeature(
                    null, null, intent, null, null, 0, null, null,
                    null, null, null, -1, null, false, false, UserHandle.USER_SYSTEM);
        } catch (Throwable t) {
            logWarn("Failed sending ACTION_SHOW_OSD", t);
        }
    }

    private static void sendHideOsdBroadcast() {
        if (sActivityManager == null) return;
        try {
            Intent intent = new Intent(ACTION_HIDE_OSD);
            intent.setComponent(new ComponentName(APP_PKG, APP_RECEIVER_CLS));
            intent.addFlags(BROADCAST_FLAGS);
            sActivityManager.broadcastIntentWithFeature(
                    null, null, intent, null, null, 0, null, null,
                    null, null, null, -1, null, false, false, UserHandle.USER_SYSTEM);
        } catch (Throwable t) {
            logWarn("Failed sending ACTION_HIDE_OSD", t);
        }
    }

    private static void sendDesktopModeChangedBroadcast(boolean active, String source) {
        if (sActivityManager == null) return;
        boolean connected;
        synchronized (STATE_LOCK) {
            connected = sConnected;
        }
        try {
            Intent intent = new Intent(ACTION_DESKTOP_MODE_CHANGED);
            intent.setComponent(new ComponentName(APP_PKG, APP_RECEIVER_CLS));
            intent.addFlags(BROADCAST_FLAGS);
            intent.putExtra("active", active);
            intent.putExtra("source", source != null ? source : DesktopWindowingController.SOURCE_BOOT_DEFAULT);
            intent.putExtra("connected", connected);
            sActivityManager.broadcastIntentWithFeature(
                    null, null, intent, null, null, 0, null, null,
                    null, null, null, -1, null, false, false, UserHandle.USER_SYSTEM);
        } catch (Throwable t) {
            logWarn("Failed sending ACTION_DESKTOP_MODE_CHANGED", t);
        }
    }

    // ---- AF_UNIX JSON-RPC Server ----

    private static void runSocketServer(String sockPath) {
        Path path = Paths.get(sockPath);
        try {
            Path parent = path.getParent();
            if (parent != null && !Files.isDirectory(parent)) {
                Files.createDirectories(parent);
            }
            Files.deleteIfExists(path);
        } catch (Exception e) {
            logWarn("Failed preparing socket path " + sockPath, e);
            System.exit(3);
            return;
        }

        try (LocalSocket bound = new LocalSocket(LocalSocket.SOCKET_STREAM)) {
            bound.bind(new LocalSocketAddress(sockPath, LocalSocketAddress.Namespace.FILESYSTEM));
            Os.chown(sockPath, 0, 0);
            Os.chmod(sockPath, 0600);
            LocalServerSocket server = new LocalServerSocket(bound.getFileDescriptor());
            logInfo("Listening on " + sockPath + " (0600 root:root)");

            while (sRunning.get()) {
                LocalSocket client = server.accept();
                if (client == null) continue;
                sWorkPool.execute(() -> handleClient(client));
            }
        } catch (Throwable t) {
            Log.e(TAG, "Socket server exited unexpectedly", t);
            System.exit(4);
        }
    }

    private static void handleClient(LocalSocket client) {
        try (LocalSocket sock = client;
             BufferedReader reader = new BufferedReader(
                     new InputStreamReader(sock.getInputStream(), StandardCharsets.UTF_8));
             OutputStream out = sock.getOutputStream()) {
            String line;
            while (sRunning.get() && (line = reader.readLine()) != null) {
                String trimmed = line.trim();
                if (trimmed.isEmpty()) continue;
                String resp = dispatchRpc(trimmed);
                if (resp != null) {
                    out.write((resp + "\n").getBytes(StandardCharsets.UTF_8));
                    out.flush();
                }
            }
        } catch (IOException ignored) {
        } catch (Throwable t) {
            logWarn("RPC client error", t);
        }
    }

    private static String dispatchRpc(String line) {
        Object id = JSONObject.NULL;
        try {
            JSONObject req = new JSONObject(line);
            if (req.has("id")) id = req.get("id");
            String method = req.optString("method", "");
            JSONObject params = req.optJSONObject("params");
            if (params == null) params = new JSONObject();

            JSONObject result = executeMethod(method, params);
            JSONObject resp = new JSONObject();
            resp.put("id", id);
            boolean ok = result.optBoolean("ok", true);
            resp.put("ok", ok);
            if (!ok && result.has("error")) {
                resp.put("error", result.optString("error", "operation failed"));
            }
            resp.put("result", result);
            return resp.toString();
        } catch (Throwable t) {
            JSONObject err = new JSONObject();
            try {
                err.put("id", id);
                err.put("ok", false);
                err.put("error", t.getClass().getSimpleName() + ": " + String.valueOf(t.getMessage()));
            } catch (JSONException ignored) {
            }
            return err.toString();
        }
    }

    private static JSONObject executeMethod(String method, JSONObject params) throws Exception {
        ensureFileObservers();
        switch (method) {
            case "ping": {
                JSONObject r = new JSONObject();
                synchronized (STATE_LOCK) {
                    r.put("ok", true);
                    r.put("pong", true);
                    r.put("pid", Process.myPid());
                    r.put("uid", Process.myUid());
                    r.put("connected", sConnected);
                    r.put("mode", sMode);
                    r.put("extDisplayId", sExtDisplayId);
                    r.put("primary", sPrimaryPref);
                    r.put("primaryDisplayId", sPrimaryDisplayId);
                    r.put("extBrightness", sExtBrightness);
                    r.put("backend", sExtBrightnessBackend);
                    r.put("dimActive", sDimEngine.isActive());
                    r.put("dimAlpha", sDimEngine.getCurrentAlpha());
                    r.put("linuxForeground", sLinuxForeground);
                    r.put("desktopWindowing", sDesktopCtrl != null && sDesktopCtrl.isActive());
                    r.put("desktopWindowingSource", sDesktopCtrl != null
                            ? sDesktopCtrl.getSource()
                            : DesktopWindowingController.SOURCE_BOOT_DEFAULT);
                }
                return r;
            }
            case "get_desktop_windowing": {
                if (sDesktopCtrl == null) {
                    JSONObject err = new JSONObject();
                    err.put("ok", false);
                    err.put("error", "desktop controller not initialized");
                    return err;
                }
                return sDesktopCtrl.buildStatusJson();
            }
            case "set_desktop_windowing": {
                if (sDesktopCtrl == null) {
                    JSONObject err = new JSONObject();
                    err.put("ok", false);
                    err.put("error", "desktop controller not initialized");
                    return err;
                }
                boolean enabled = params.optBoolean("enabled", false);
                String source = params.optString("source", "rpc");
                return sDesktopCtrl.setManualEnabled(enabled, source);
            }
            case "ddc_status":
                return buildDdcStatusJson();
            case "get_ext_brightness":
                synchronized (STATE_LOCK) {
                    if (!sConnected || sExtDisplayId <= 0) {
                        refreshExternalDisplayInfoLocked();
                    }
                }
                return buildBrightnessJson();
            case "set_ext_brightness": {
                int val = params.optInt("value", sExtBrightness);
                boolean showOsd = params.optBoolean("showOsd", false);
                String source = params.optString("source", "rpc");
                return setExternalBrightness(val, showOsd, source);
            }
            case "step_ext_brightness": {
                int delta = params.optInt("delta", 0);
                boolean showOsd = params.optBoolean("showOsd", false);
                String source = params.optString("source", "rpc");
                return stepExternalBrightness(delta, showOsd, source);
            }
            case "get_int_brightness": {
                JSONObject r = new JSONObject();
                r.put("ok", true);
                r.put("brightness", getInternalBrightnessPercent());
                return r;
            }
            case "set_int_brightness": {
                if (isDisplay0Locked()) {
                    JSONObject r = new JSONObject();
                    r.put("ok", false);
                    r.put("error", "display0_locked_in_external_only");
                    r.put("brightness", getInternalBrightnessPercent());
                    return r;
                }
                int val = clampBrightness(params.optInt("value", 50));
                boolean ok = setInternalBrightnessPercent(val);
                JSONObject r = new JSONObject();
                r.put("ok", ok);
                r.put("brightness", getInternalBrightnessPercent());
                return r;
            }
            case "teardown_dim": {
                synchronized (STATE_LOCK) {
                    sDimEngine.teardown();
                }
                JSONObject r = new JSONObject();
                r.put("ok", true);
                r.put("dimActive", false);
                return r;
            }
            case "migrate_focused_to_ext": {
                int reqExtId = params.optInt("extDisplayId", -1);
                if (reqExtId <= Display.DEFAULT_DISPLAY) {
                    synchronized (STATE_LOCK) {
                        if (sExtDisplayId <= 0) refreshExternalDisplayInfoLocked();
                        reqExtId = sExtDisplayId;
                    }
                }
                return migrateFocusedTaskToExternal(reqExtId);
            }
            case "evacuate_ext_to_internal": {
                int reqExtId = params.optInt("extDisplayId", -1);
                if (reqExtId <= Display.DEFAULT_DISPLAY) {
                    synchronized (STATE_LOCK) {
                        if (sExtDisplayId <= 0) refreshExternalDisplayInfoLocked();
                        reqExtId = sExtDisplayId;
                    }
                }
                return evacuateExternalTasksToInternal(reqExtId);
            }
            case "get_primary_display": {
                synchronized (STATE_LOCK) {
                    sPrimaryDisplayId = sPrimaryCtrl.getLivePrimaryDisplayId(sDisplayManager);
                }
                return buildPrimaryJson();
            }
            case "set_primary_display": {
                String pref = params.optString("primary", "internal");
                if (!"internal".equals(pref) && !"external".equals(pref)) {
                    JSONObject err = new JSONObject();
                    err.put("ok", false);
                    err.put("error", "invalid primary: " + pref);
                    return err;
                }
                boolean moveFocus = params.optBoolean("moveFocus", true);
                String mode;
                int extId;
                boolean connected;
                synchronized (STATE_LOCK) {
                    sPrimaryPref = pref;
                    if (params.has("mode") && isValidMode(params.optString("mode", ""))) {
                        sMode = params.optString("mode");
                    }
                    refreshExternalDisplayInfoLocked();
                    if (params.optInt("extDisplayId", -1) > 0 && sExtDisplayId <= 0) {
                        sExtDisplayId = params.optInt("extDisplayId");
                        sConnected = true;
                    }
                    mode = sMode;
                    extId = sExtDisplayId;
                    connected = sConnected;
                }
                int livePrimary = sPrimaryCtrl.applyPrimary(
                        sDisplayManager, pref, mode, extId, connected, moveFocus);
                boolean internalOffNow;
                synchronized (STATE_LOCK) {
                    sPrimaryDisplayId = livePrimary;
                    internalOffNow = sInternalOff;
                }
                publishGlobalStateContractLocked(connected, extId, mode, pref, internalOffNow);
                writeRuntimeEnvAtomic();
                schedulePersist();
                return buildPrimaryJson();
            }
            case "sync_state": {
                boolean moveFocus = params.optBoolean("moveFocus", false);
                boolean brightnessExplicit = params.optBoolean("brightnessExplicit", false);
                boolean connected;
                int extId;
                String mode;
                String primaryPref;
                boolean internalOff;
                int brightnessToPublish;
                synchronized (STATE_LOCK) {
                    if (params.has("mode") && isValidMode(params.optString("mode", ""))) {
                        sMode = params.optString("mode");
                    }
                    if (params.has("freq")) {
                        String f = params.optString("freq", sFreq);
                        if (isValidFreq(f)) sFreq = f;
                    }
                    if (params.has("targetMode")) {
                        String tm = params.optString("targetMode", sTargetMode);
                        if (!tm.isEmpty()) sTargetMode = tm;
                    }
                    if (params.has("primary")) {
                        String pr = params.optString("primary", sPrimaryPref);
                        if ("internal".equals(pr) || "external".equals(pr)) sPrimaryPref = pr;
                    }
                    if (brightnessExplicit && params.has("extBrightness")) {
                        sExtBrightness = clampBrightness(params.optInt("extBrightness", sExtBrightness));
                    }
                    if (params.has("internalOff")) {
                        sInternalOff = params.optBoolean("internalOff", sInternalOff);
                    }
                    if (params.has("name")) {
                        String n = params.optString("name", "");
                        if (!n.isEmpty()) sExtName = n;
                    }
                    if (params.has("connected")) {
                        sConnected = params.optBoolean("connected", sConnected);
                    }
                    if (sConnected) {
                        refreshExternalDisplayInfoLocked();
                        if (sDdcProbe.isRecoverable()) {
                            sDdcProbe.probe();
                            sExtBrightnessBackend = sDdcProbe.getBackendName();
                        }
                    } else {
                        sInternalOff = false;
                        sExtDisplayId = -1;
                        sExtLayerStack = -1;
                        sExtWidth = 0;
                        sExtHeight = 0;
                    }
                    applyExternalBrightnessLocked();
                    connected = sConnected;
                    extId = sExtDisplayId;
                    mode = sMode;
                    primaryPref = sPrimaryPref;
                    internalOff = sInternalOff;
                    brightnessToPublish = sExtBrightness;
                }
                publishGlobalStateContractLocked(connected, extId, mode, primaryPref, internalOff);
                if (brightnessExplicit) {
                    publishGlobalBrightnessNow(brightnessToPublish);
                }
                if (!connected) {
                    sPrimaryCtrl.resetToDefault(sDisplayManager);
                    sendHideOsdBroadcast();
                }
                int livePrimary = sPrimaryCtrl.applyPrimary(
                        sDisplayManager, primaryPref, mode, extId, connected, moveFocus);
                synchronized (STATE_LOCK) {
                    sPrimaryDisplayId = livePrimary;
                }
                if (sDesktopCtrl != null) {
                    sDesktopCtrl.onExternalDisplayState(connected, mode, extId, internalOff);
                }
                writeRuntimeEnvAtomic();
                JSONObject r = buildPrimaryJson();
                r.put("brightness", sExtBrightness);
                r.put("backend", sExtBrightnessBackend);
                r.put("dimActive", sDimEngine.isActive());
                r.put("dimAlpha", sDimEngine.getCurrentAlpha());
                r.put("linuxForeground", sLinuxForeground);
                r.put("desktopWindowing", sDesktopCtrl != null && sDesktopCtrl.isActive());
                r.put("desktopWindowingSource", sDesktopCtrl != null
                        ? sDesktopCtrl.getSource()
                        : DesktopWindowingController.SOURCE_BOOT_DEFAULT);
                return r;
            }
            case "notify_linux_foreground": {
                boolean fg = params.optBoolean("foreground", false);
                int dispId = params.optInt("displayId", -1);
                boolean changed;
                synchronized (STATE_LOCK) {
                    changed = (sLinuxForeground != fg || sLinuxDisplayId != dispId);
                    sLinuxForeground = fg;
                    sLinuxDisplayId = dispId;
                }
                if (fg) {
                    sendHideOsdBroadcast();
                }
                if (changed) {
                    writeRuntimeEnvAtomic();
                    patchAppStateFile();
                }
                JSONObject r = new JSONObject();
                r.put("ok", true);
                r.put("linuxForeground", fg);
                r.put("linuxDisplayId", dispId);
                return r;
            }
            case "handle_android_key": {
                String key = params.optString("key", "");
                String device = params.optString("device", "");
                return handleAndroidKey(key, device);
            }
            case "handle_linux_unlocked_brightness": {
                String key = params.optString("key", "");
                boolean small = params.optBoolean("small", false);
                int linuxDispId = params.optInt("linuxDisplayId", -1);
                String device = params.optString("device", "");
                return handleLinuxUnlockedBrightness(key, small, linuxDispId, device);
            }
            case "active_display":
                return buildActiveDisplayJson();
            case "show_osd": {
                if (isLinuxForegroundNow()) {
                    JSONObject r = new JSONObject();
                    r.put("ok", true);
                    r.put("suppressed", true);
                    r.put("reason", "linux_foreground");
                    return r;
                }
                String type = params.optString("type", "brightness");
                int displayId = params.optInt("displayId", sExtDisplayId > 0 ? sExtDisplayId : 0);
                int value = params.optInt("value", sExtBrightness);
                boolean muted = params.optBoolean("muted", false);
                String target = params.optString("target", displayId > 0 ? "external" : "internal");
                String label = params.optString("label", displayId > 0 ? sExtName : "内置屏幕");
                String backend = params.optString("backend", sExtBrightnessBackend);
                sendShowOsdBroadcast(type, displayId, value, muted, target, label, backend);
                JSONObject r = new JSONObject();
                r.put("ok", true);
                r.put("shown", true);
                return r;
            }
            case "hide_osd": {
                sendHideOsdBroadcast();
                JSONObject r = new JSONObject();
                r.put("ok", true);
                return r;
            }
            default: {
                JSONObject err = new JSONObject();
                err.put("ok", false);
                err.put("error", "unknown method: " + method);
                return err;
            }
        }
    }

    // ---- JSON Builders ----

    private static JSONObject buildBrightnessJson() throws JSONException {
        JSONObject r = new JSONObject();
        synchronized (STATE_LOCK) {
            r.put("ok", true);
            r.put("brightness", sExtBrightness);
            r.put("backend", sExtBrightnessBackend);
            r.put("displayId", sExtDisplayId);
            r.put("layerStack", sExtLayerStack);
            r.put("name", sExtName);
            r.put("connected", sConnected);
            r.put("dimActive", sDimEngine.isActive());
            r.put("dimAlpha", sDimEngine.getCurrentAlpha());
        }
        return r;
    }

    private static JSONObject buildPrimaryJson() throws JSONException {
        JSONObject r = new JSONObject();
        synchronized (STATE_LOCK) {
            r.put("ok", true);
            r.put("primary", sPrimaryPref);
            r.put("primaryDisplayId", sPrimaryDisplayId);
            r.put("extDisplayId", sExtDisplayId);
            r.put("mode", sMode);
            r.put("connected", sConnected);
        }
        return r;
    }

    private static JSONObject buildDdcStatusJson() throws JSONException {
        JSONObject r = new JSONObject();
        r.put("ok", true);
        r.put("available", sDdcProbe.isAvailable());
        r.put("backend", sDdcProbe.getBackendName());
        r.put("busNumber", sDdcProbe.getBusNumber());
        r.put("adapterName", sDdcProbe.getAdapterName());
        r.put("devNodePresent", sDdcProbe.isDevNodePresent());
        r.put("reason", sDdcProbe.getProbeReason());
        r.put("dimActive", sDimEngine.isActive());
        r.put("dimAlpha", sDimEngine.getCurrentAlpha());
        return r;
    }

    private static JSONObject buildActiveDisplayJson() throws JSONException {
        int extId;
        synchronized (STATE_LOCK) {
            extId = sExtDisplayId;
        }
        int active = resolveActiveDisplayId(extId);
        JSONObject r = new JSONObject();
        r.put("ok", true);
        r.put("activeDisplayId", active);
        synchronized (FOCUS_TRACK_LOCK) {
            r.put("focusedDisplayId", sLastFocusedDisplayId);
            r.put("mouseDisplayId", sLastMouseDisplayId);
        }
        r.put("extDisplayId", extId);
        r.put("linuxForeground", isLinuxForegroundNow());
        return r;
    }

    // ---- D3/D4 Focused-App Migration & External Evacuation ----

    private static boolean isMigratableUserTask(ActivityManager.RunningTaskInfo t) {
        if (t == null || t.topActivity == null) return false;
        if (t.getActivityType() != WindowConfiguration.ACTIVITY_TYPE_STANDARD) return false;
        String pkg = t.topActivity.getPackageName();
        String cls = t.topActivity.getClassName();
        if ("com.android.systemui".equals(pkg)) return false;
        if (DESKTOP_WALLPAPER_CLS.equals(cls)) return false;
        if (WINP_ACTIVITY_CLS.equals(cls)) return false;
        if (isBrightnessDialogComponent(t.topActivity)) return false;
        return true;
    }

    private static boolean isStandaloneRootTaskOnDisplay(
            IActivityTaskManager atm, int displayId, int taskId) {
        try {
            List<ActivityTaskManager.RootTaskInfo> roots = atm.getAllRootTaskInfosOnDisplay(displayId);
            if (roots != null) {
                for (ActivityTaskManager.RootTaskInfo r : roots) {
                    if (r != null && r.taskId == taskId) {
                        return r.childTaskIds == null || r.childTaskIds.length <= 1;
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return false;
    }

    private static JSONObject migrateFocusedTaskToExternal(int extId) throws JSONException {
        JSONObject res = new JSONObject();
        res.put("extDisplayId", extId);
        if (extId <= Display.DEFAULT_DISPLAY) {
            res.put("ok", false);
            res.put("migrated", false);
            res.put("reason", "invalid_ext_display");
            return res;
        }
        try {
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm == null) {
                res.put("ok", false);
                res.put("migrated", false);
                res.put("reason", "atm_unavailable");
                return res;
            }

            // D3/D4 rule: If external display ALREADY has any visible user app/Linux window,
            // leave existing external windows completely untouched.
            List<ActivityManager.RunningTaskInfo> extTasks = atm.getTasks(32, false, false, extId);
            if (extTasks != null) {
                for (ActivityManager.RunningTaskInfo t : extTasks) {
                    if (t != null && t.displayId == extId && t.isVisible() && isMigratableUserTask(t)) {
                        res.put("ok", true);
                        res.put("migrated", false);
                        res.put("reason", "ext_not_empty");
                        res.put("existingTaskId", t.taskId);
                        res.put("existingComponent", t.topActivity.flattenToShortString());
                        return res;
                    }
                }
            }

            // External display is empty: locate the top-most visible user task on Display 0
            // (including Linux DisplayActivity if open underneath WinPActivity).
            ActivityManager.RunningTaskInfo candidate = null;
            List<ActivityManager.RunningTaskInfo> d0Tasks =
                    atm.getTasks(32, false, false, Display.DEFAULT_DISPLAY);
            if (d0Tasks != null) {
                for (ActivityManager.RunningTaskInfo t : d0Tasks) {
                    if (t == null || t.displayId != Display.DEFAULT_DISPLAY || !t.isVisible()) {
                        continue;
                    }
                    int actType = t.getActivityType();
                    if (actType == WindowConfiguration.ACTIVITY_TYPE_HOME
                            || actType == WindowConfiguration.ACTIVITY_TYPE_RECENTS) {
                        // Top-most visible task on Display 0 is Home/Launcher (skip past WinP only)
                        break;
                    }
                    if (!isMigratableUserTask(t)) {
                        continue;
                    }
                    candidate = t;
                    break;
                }
            }

            if (candidate == null) {
                res.put("ok", true);
                res.put("migrated", false);
                res.put("reason", "no_visible_d0_user_task");
                return res;
            }

            boolean moved = false;
            boolean standaloneRoot = isStandaloneRootTaskOnDisplay(
                    atm, Display.DEFAULT_DISPLAY, candidate.taskId);
            if (standaloneRoot
                    && candidate.getWindowingMode() != WindowConfiguration.WINDOWING_MODE_FREEFORM) {
                atm.moveRootTaskToDisplayOnTopOrBottom(candidate.taskId, extId, true);
                moved = true;
            } else if (sDesktopCtrl != null
                    && candidate.getWindowingMode() == WindowConfiguration.WINDOWING_MODE_FREEFORM) {
                moved = sDesktopCtrl.moveTaskToDisplayDesk(candidate.taskId, extId);
                if (!moved && sDesktopCtrl.moveTaskOutOfDesk(candidate.taskId)) {
                    try {
                        Thread.sleep(100L);
                    } catch (InterruptedException ignored) {
                        Thread.currentThread().interrupt();
                    }
                    atm.moveRootTaskToDisplayOnTopOrBottom(candidate.taskId, extId, true);
                    moved = true;
                }
            } else {
                try {
                    atm.moveRootTaskToDisplayOnTopOrBottom(candidate.taskId, extId, true);
                    moved = true;
                } catch (Throwable moveErr) {
                    logWarn("Direct moveRootTaskToDisplay failed for task #" + candidate.taskId, moveErr);
                }
            }

            if (moved) {
                try {
                    atm.focusTopTask(extId);
                } catch (Throwable ignored) {
                }
                logInfo("Migrated focused task #" + candidate.taskId + " ("
                        + candidate.topActivity.flattenToShortString()
                        + ") Display 0 -> Display " + extId);
            }
            res.put("ok", true);
            res.put("migrated", moved);
            res.put("taskId", candidate.taskId);
            res.put("component", candidate.topActivity.flattenToShortString());
            return res;
        } catch (Throwable t) {
            logWarn("migrateFocusedTaskToExternal(" + extId + ") failed", t);
            res.put("ok", false);
            res.put("migrated", false);
            res.put("error", t.getClass().getSimpleName() + ": " + String.valueOf(t.getMessage()));
            return res;
        }
    }

    private static JSONObject evacuateExternalTasksToInternal(int extId) throws JSONException {
        JSONObject res = new JSONObject();
        res.put("extDisplayId", extId);
        int evacuated = 0;
        if (extId <= Display.DEFAULT_DISPLAY) {
            res.put("ok", true);
            res.put("evacuated", 0);
            return res;
        }
        try {
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm == null) {
                res.put("ok", false);
                res.put("evacuated", 0);
                return res;
            }
            List<ActivityManager.RunningTaskInfo> toMove = new ArrayList<>();
            List<ActivityManager.RunningTaskInfo> extTasks = atm.getTasks(32, false, false, extId);
            if (extTasks != null) {
                for (ActivityManager.RunningTaskInfo t : extTasks) {
                    if (t != null && t.displayId == extId && isMigratableUserTask(t)) {
                        toMove.add(t);
                    }
                }
            }
            // Move bottom-to-top so the previously top-most external app lands on top of Display 0.
            Collections.reverse(toMove);
            for (ActivityManager.RunningTaskInfo t : toMove) {
                try {
                    boolean standalone = isStandaloneRootTaskOnDisplay(atm, extId, t.taskId);
                    if (standalone
                            && t.getWindowingMode() != WindowConfiguration.WINDOWING_MODE_FREEFORM) {
                        atm.moveRootTaskToDisplayOnTopOrBottom(
                                t.taskId, Display.DEFAULT_DISPLAY, true);
                        evacuated++;
                    } else if (sDesktopCtrl != null
                            && t.getWindowingMode() == WindowConfiguration.WINDOWING_MODE_FREEFORM) {
                        if (sDesktopCtrl.isActive()
                                && sDesktopCtrl.moveTaskToDisplayDesk(
                                        t.taskId, Display.DEFAULT_DISPLAY)) {
                            evacuated++;
                        } else if (sDesktopCtrl.moveTaskOutOfDesk(t.taskId)) {
                            try {
                                Thread.sleep(80L);
                            } catch (InterruptedException ignored) {
                                Thread.currentThread().interrupt();
                            }
                            atm.moveRootTaskToDisplayOnTopOrBottom(
                                    t.taskId, Display.DEFAULT_DISPLAY, true);
                            evacuated++;
                        }
                    } else if (standalone) {
                        atm.moveRootTaskToDisplayOnTopOrBottom(
                                t.taskId, Display.DEFAULT_DISPLAY, true);
                        evacuated++;
                    }
                } catch (Throwable moveErr) {
                    logWarn("Failed evacuating task #" + t.taskId + " from Display " + extId, moveErr);
                }
            }
            if (evacuated > 0) {
                try {
                    atm.focusTopTask(Display.DEFAULT_DISPLAY);
                } catch (Throwable ignored) {
                }
                logInfo("Evacuated " + evacuated + " task(s) from Display " + extId + " -> Display 0");
            }
            res.put("ok", true);
            res.put("evacuated", evacuated);
            return res;
        } catch (Throwable t) {
            logWarn("evacuateExternalTasksToInternal(" + extId + ") failed", t);
            res.put("ok", false);
            res.put("evacuated", evacuated);
            res.put("error", t.getClass().getSimpleName() + ": " + String.valueOf(t.getMessage()));
            return res;
        }
    }

    // ---- Utilities ----

    private static boolean isValidMode(String m) {
        return "mirror".equals(m)
                || "extend".equals(m)
                || "external_only".equals(m)
                || "disabled".equals(m);
    }

    private static boolean isValidFreq(String f) {
        if (f == null || f.isEmpty()) return false;
        int hz = parseIntSafe(f, -1);
        return hz >= 20 && hz <= 360;
    }

    private static int clampBrightness(int v) {
        return Math.max(MIN_BRIGHTNESS, Math.min(MAX_BRIGHTNESS, v));
    }

    private static int parseIntSafe(String s, int def) {
        if (s == null || s.isEmpty()) return def;
        try {
            return Integer.parseInt(s.trim());
        } catch (NumberFormatException e) {
            return def;
        }
    }

    private static void logInfo(String msg) {
        Log.i(TAG, msg);
        System.out.println(TAG + ": " + msg);
        System.out.flush();
    }

    private static void logWarn(String msg, Throwable t) {
        if (t != null) {
            Log.w(TAG, msg, t);
            System.err.println(TAG + ": WARN " + msg + ": " + t);
        } else {
            Log.w(TAG, msg);
            System.err.println(TAG + ": WARN " + msg);
        }
        System.err.flush();
    }
}
