package com.lenovo.mojito.sysctrl;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.BatteryManager;
import android.os.IBinder;
import android.os.ParcelFileDescriptor;
import android.os.ServiceManager;
import android.util.Log;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.Executor;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Bridges Android BatteryService (in-process IBinder.dump(), zero fork) +
 * BatteryManager properties (and optional BroadcastReceiver when hosted in an
 * AMS ProcessRecord) to the Debian Linux UPower D-Bus service without reading
 * sysfs_batteryinfo (forbidden for coredomain by AOSP domain.te:1639).
 */
public final class BatteryController {
    private static final String TAG = "MojitoBatteryCtrl";
    private static final String BATTERY_SERVICE_NAME = "battery";

    private final Context context;
    private final BatteryManager batteryManager;
    private final Runnable onChanged;
    private final Object lock = new Object();
    private final ExecutorService dumpExecutor = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "sysctrl-battery-dump");
        t.setDaemon(true);
        return t;
    });

    private volatile boolean receiverRegistered = false;
    private volatile boolean batteryServiceAvailable = false;
    private volatile String lastSignature = "";

    private boolean hasDumpOrIntentData = false;
    private boolean present = true;
    private int level = -1;
    private int scale = 100;
    private int status = BatteryManager.BATTERY_STATUS_UNKNOWN;
    private int plugged = 0;
    private int health = BatteryManager.BATTERY_HEALTH_GOOD;
    private int voltageMv = 0;
    private int temperatureDeciC = 0;
    private String technology = "Li-ion";
    private int chargeCounterUah = 0;
    private int maxCapacityUah = 0;
    private int designCapacityUah = 0;
    private int cycleCount = -1;
    private boolean lowBattery = false;
    private long lastUpdateSec = 0L;

    public BatteryController(Context ctx, Executor callbackExecutor, Runnable onChanged) {
        this.context = ctx;
        BatteryManager bm = null;
        try {
            bm = ctx.getSystemService(BatteryManager.class);
        } catch (Throwable t) {
            Log.w(TAG, "Failed obtaining BatteryManager from Context", t);
        }
        if (bm == null) {
            try {
                bm = new BatteryManager();
            } catch (Throwable t) {
                Log.w(TAG, "Failed constructing fallback BatteryManager", t);
            }
        }
        this.batteryManager = bm;
        this.onChanged = onChanged;
        registerReceiver(callbackExecutor);
        // Standalone app_process does not have an AMS ProcessRecord, so
        // registerReceiver() returns null for sticky broadcasts. Seed initial
        // state directly from BatteryService Binder dump (zero fork, <1ms).
        refreshFromBatteryService();
        checkSignatureChanged();
    }

    private void registerReceiver(Executor callbackExecutor) {
        try {
            IntentFilter filter = new IntentFilter();
            filter.addAction(Intent.ACTION_BATTERY_CHANGED);
            filter.addAction(Intent.ACTION_POWER_CONNECTED);
            filter.addAction(Intent.ACTION_POWER_DISCONNECTED);
            filter.addAction(Intent.ACTION_BATTERY_LOW);
            filter.addAction(Intent.ACTION_BATTERY_OKAY);
            BroadcastReceiver receiver = new BroadcastReceiver() {
                @Override
                public void onReceive(Context c, Intent intent) {
                    if (intent == null) {
                        return;
                    }
                    boolean changed = handleBroadcast(intent);
                    if (changed && onChanged != null) {
                        if (callbackExecutor != null) {
                            callbackExecutor.execute(onChanged);
                        } else {
                            onChanged.run();
                        }
                    }
                }
            };
            Intent sticky = context.registerReceiver(receiver, filter, Context.RECEIVER_EXPORTED);
            if (sticky != null) {
                receiverRegistered = true;
                updateFromIntent(sticky);
            } else {
                receiverRegistered = false;
            }
        } catch (Throwable t) {
            receiverRegistered = false;
            Log.w(TAG, "Failed registering battery BroadcastReceiver", t);
        }
    }

    public boolean isReceiverRegistered() {
        return receiverRegistered;
    }

    public boolean isBatteryServiceAvailable() {
        return batteryServiceAvailable;
    }

    private boolean handleBroadcast(Intent intent) {
        String action = intent.getAction();
        if (Intent.ACTION_BATTERY_CHANGED.equals(action)) {
            return updateFromIntent(intent);
        }
        synchronized (lock) {
            if (Intent.ACTION_BATTERY_LOW.equals(action)) {
                lowBattery = true;
            } else if (Intent.ACTION_BATTERY_OKAY.equals(action)) {
                lowBattery = false;
            }
        }
        refreshFromBatteryService();
        return checkSignatureChanged();
    }

    private void refreshStickyQuiet() {
        if (!receiverRegistered) {
            return;
        }
        try {
            Intent sticky = context.registerReceiver(
                    null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
            if (sticky != null) {
                updateFromIntent(sticky);
            }
        } catch (Throwable ignored) {
        }
    }

    private static int parseIntSafe(String raw, int fallback) {
        if (raw == null || raw.isEmpty()) {
            return fallback;
        }
        try {
            return Integer.parseInt(raw.trim());
        } catch (NumberFormatException ignored) {
            return fallback;
        }
    }

    /**
     * Queries Android's BatteryService ("battery") in-process via IBinder.dump()
     * over a pipe (<1ms, zero subprocess fork, zero sysfs_batteryinfo access).
     */
    private boolean refreshFromBatteryService() {
        IBinder batteryBinder = ServiceManager.getService(BATTERY_SERVICE_NAME);
        if (batteryBinder == null) {
            batteryServiceAvailable = false;
            return false;
        }
        ParcelFileDescriptor[] pipe;
        try {
            pipe = ParcelFileDescriptor.createPipe();
        } catch (IOException e) {
            Log.w(TAG, "Failed creating pipe for BatteryService dump", e);
            return false;
        }
        final ParcelFileDescriptor readEnd = pipe[0];
        final ParcelFileDescriptor writeEnd = pipe[1];
        dumpExecutor.execute(() -> {
            try {
                batteryBinder.dump(writeEnd.getFileDescriptor(), new String[0]);
            } catch (Throwable t) {
                Log.w(TAG, "BatteryService.dump() failed", t);
            } finally {
                try {
                    writeEnd.close();
                } catch (IOException ignored) {
                }
            }
        });

        boolean parsedAny = false;
        boolean dAc = false;
        boolean dUsb = false;
        boolean dWireless = false;
        boolean dDock = false;
        boolean hasAc = false;
        boolean hasUsb = false;
        boolean hasWireless = false;
        boolean hasDock = false;
        boolean dPresent = true;
        boolean hasPresent = false;
        int dLevel = -1;
        int dScale = 100;
        int dStatus = BatteryManager.BATTERY_STATUS_UNKNOWN;
        int dHealth = BatteryManager.BATTERY_HEALTH_GOOD;
        int dVoltageMv = 0;
        boolean hasVoltage = false;
        int dTempDeciC = 0;
        boolean hasTemp = false;
        String dTech = null;
        int dChargeCounter = -1;
        int dMaxCap = -1;
        int dDesignCap = -1;

        try (ParcelFileDescriptor autoCloseRead = readEnd;
             BufferedReader br = new BufferedReader(
                     new InputStreamReader(
                             new FileInputStream(autoCloseRead.getFileDescriptor()),
                             StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                int colon = line.indexOf(':');
                if (colon <= 0) {
                    continue;
                }
                String key = line.substring(0, colon).trim();
                String val = line.substring(colon + 1).trim();
                switch (key) {
                    case "AC powered":
                        dAc = "true".equalsIgnoreCase(val);
                        hasAc = true;
                        parsedAny = true;
                        break;
                    case "USB powered":
                        dUsb = "true".equalsIgnoreCase(val);
                        hasUsb = true;
                        parsedAny = true;
                        break;
                    case "Wireless powered":
                        dWireless = "true".equalsIgnoreCase(val);
                        hasWireless = true;
                        parsedAny = true;
                        break;
                    case "Dock powered":
                        dDock = "true".equalsIgnoreCase(val);
                        hasDock = true;
                        parsedAny = true;
                        break;
                    case "Charge counter":
                        dChargeCounter = parseIntSafe(val, dChargeCounter);
                        parsedAny = true;
                        break;
                    case "status":
                        dStatus = parseIntSafe(val, dStatus);
                        parsedAny = true;
                        break;
                    case "health":
                        dHealth = parseIntSafe(val, dHealth);
                        parsedAny = true;
                        break;
                    case "present":
                        dPresent = "true".equalsIgnoreCase(val);
                        hasPresent = true;
                        parsedAny = true;
                        break;
                    case "level":
                        dLevel = parseIntSafe(val, dLevel);
                        parsedAny = true;
                        break;
                    case "scale": {
                        int sc = parseIntSafe(val, 100);
                        dScale = sc > 0 ? sc : 100;
                        parsedAny = true;
                        break;
                    }
                    case "voltage":
                        dVoltageMv = parseIntSafe(val, dVoltageMv);
                        hasVoltage = true;
                        parsedAny = true;
                        break;
                    case "temperature":
                        dTempDeciC = parseIntSafe(val, dTempDeciC);
                        hasTemp = true;
                        parsedAny = true;
                        break;
                    case "technology":
                        if (!val.isEmpty()) {
                            dTech = val;
                        }
                        parsedAny = true;
                        break;
                    case "Maximum capacity":
                        dMaxCap = parseIntSafe(val, dMaxCap);
                        parsedAny = true;
                        break;
                    case "Design capacity":
                        dDesignCap = parseIntSafe(val, dDesignCap);
                        parsedAny = true;
                        break;
                    default:
                        break;
                }
            }
        } catch (IOException e) {
            Log.w(TAG, "Failed reading BatteryService dump pipe", e);
            return false;
        }

        if (!parsedAny) {
            batteryServiceAvailable = false;
            return false;
        }

        batteryServiceAvailable = true;
        synchronized (lock) {
            hasDumpOrIntentData = true;
            if (hasPresent) {
                present = dPresent;
            }
            if (dLevel >= 0) {
                level = dLevel;
            }
            scale = dScale > 0 ? dScale : 100;
            if (dStatus != BatteryManager.BATTERY_STATUS_UNKNOWN) {
                status = dStatus;
            }
            if (hasAc || hasUsb || hasWireless || hasDock) {
                int p = 0;
                if (dAc) {
                    p |= BatteryManager.BATTERY_PLUGGED_AC;
                }
                if (dUsb) {
                    p |= BatteryManager.BATTERY_PLUGGED_USB;
                }
                if (dWireless) {
                    p |= BatteryManager.BATTERY_PLUGGED_WIRELESS;
                }
                if (dDock) {
                    p |= BatteryManager.BATTERY_PLUGGED_DOCK;
                }
                plugged = p;
            }
            health = dHealth;
            if (hasVoltage && dVoltageMv >= 0) {
                voltageMv = dVoltageMv;
            }
            if (hasTemp) {
                temperatureDeciC = dTempDeciC;
            }
            if (dTech != null && !dTech.isEmpty()) {
                technology = dTech;
            }
            if (dChargeCounter >= 0) {
                chargeCounterUah = dChargeCounter;
            }
            if (dMaxCap > 0) {
                maxCapacityUah = dMaxCap;
            }
            if (dDesignCap > 0) {
                designCapacityUah = dDesignCap;
            }
            int pctInt = computePercentIntLocked();
            lowBattery = present && plugged == 0 && pctInt >= 0 && pctInt <= 15;
            lastUpdateSec = System.currentTimeMillis() / 1000L;
        }
        return true;
    }

    private boolean updateFromIntent(Intent intent) {
        synchronized (lock) {
            hasDumpOrIntentData = true;
            present = intent.getBooleanExtra(BatteryManager.EXTRA_PRESENT, true);
            level = intent.getIntExtra(BatteryManager.EXTRA_LEVEL, level);
            int sc = intent.getIntExtra(BatteryManager.EXTRA_SCALE, scale);
            scale = sc > 0 ? sc : 100;
            status = intent.getIntExtra(BatteryManager.EXTRA_STATUS, status);
            plugged = intent.getIntExtra(BatteryManager.EXTRA_PLUGGED, plugged);
            health = intent.getIntExtra(BatteryManager.EXTRA_HEALTH, health);
            voltageMv = intent.getIntExtra(BatteryManager.EXTRA_VOLTAGE, voltageMv);
            temperatureDeciC = intent.getIntExtra(
                    BatteryManager.EXTRA_TEMPERATURE, temperatureDeciC);
            String tech = intent.getStringExtra(BatteryManager.EXTRA_TECHNOLOGY);
            if (tech != null && !tech.isEmpty()) {
                technology = tech;
            }
            int cc = intent.getIntExtra(BatteryManager.EXTRA_CHARGE_COUNTER, -1);
            if (cc >= 0) {
                chargeCounterUah = cc;
            }
            int mc = intent.getIntExtra(BatteryManager.EXTRA_MAXIMUM_CAPACITY, -1);
            if (mc > 0) {
                maxCapacityUah = mc;
            }
            int dc = intent.getIntExtra(BatteryManager.EXTRA_DESIGN_CAPACITY, -1);
            if (dc > 0) {
                designCapacityUah = dc;
            }
            int cycles = intent.getIntExtra(BatteryManager.EXTRA_CYCLE_COUNT, -1);
            if (cycles >= 0) {
                cycleCount = cycles;
            }
            if (intent.hasExtra(BatteryManager.EXTRA_BATTERY_LOW)) {
                lowBattery = intent.getBooleanExtra(BatteryManager.EXTRA_BATTERY_LOW, lowBattery);
            }
            lastUpdateSec = System.currentTimeMillis() / 1000L;
        }
        return checkSignatureChanged();
    }

    private String computeSignatureLocked() {
        int pct = computePercentIntLocked();
        int tempWhole = Math.round(temperatureDeciC / 10.0f);
        int voltBucket = voltageMv / 50;
        return present + "|" + pct + "|" + status + "|" + plugged + "|"
                + health + "|" + lowBattery + "|" + tempWhole + "|" + voltBucket;
    }

    private int computePercentIntLocked() {
        if (level >= 0 && scale > 0) {
            return Math.max(0, Math.min(100, Math.round((level * 100.0f) / scale)));
        }
        return -1;
    }

    private boolean checkSignatureChanged() {
        String sig;
        synchronized (lock) {
            sig = computeSignatureLocked();
        }
        if (!sig.equals(lastSignature)) {
            lastSignature = sig;
            return true;
        }
        return false;
    }

    public boolean pollCheckChanged() {
        if (!refreshFromBatteryService()) {
            refreshStickyQuiet();
        }
        return checkSignatureChanged();
    }

    private static String statusToName(int st) {
        switch (st) {
            case BatteryManager.BATTERY_STATUS_CHARGING:
                return "charging";
            case BatteryManager.BATTERY_STATUS_DISCHARGING:
                return "discharging";
            case BatteryManager.BATTERY_STATUS_NOT_CHARGING:
                return "not_charging";
            case BatteryManager.BATTERY_STATUS_FULL:
                return "full";
            default:
                return "unknown";
        }
    }

    private int queryIntPropSafe(int propId, int fallback) {
        BatteryManager bm = batteryManager;
        if (bm == null) {
            return fallback;
        }
        try {
            int val = bm.getIntProperty(propId);
            return val != Integer.MIN_VALUE ? val : fallback;
        } catch (Throwable ignored) {
            return fallback;
        }
    }

    private long queryLongPropSafe(int propId, long fallback) {
        BatteryManager bm = batteryManager;
        if (bm == null) {
            return fallback;
        }
        try {
            long val = bm.getLongProperty(propId);
            return val != Long.MIN_VALUE ? val : fallback;
        } catch (Throwable ignored) {
            return fallback;
        }
    }

    private long queryChargeTimeRemainingMsSafe() {
        BatteryManager bm = batteryManager;
        if (bm == null) {
            return -1L;
        }
        try {
            return bm.computeChargeTimeRemaining();
        } catch (Throwable ignored) {
            return -1L;
        }
    }

    public JSONObject getStatusJson() throws JSONException {
        if (!refreshFromBatteryService()) {
            boolean needSticky;
            synchronized (lock) {
                needSticky = !hasDumpOrIntentData;
            }
            if (needSticky) {
                refreshStickyQuiet();
            }
        }

        int currentNowUa = queryIntPropSafe(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW, 0);
        int currentAvgUa = queryIntPropSafe(BatteryManager.BATTERY_PROPERTY_CURRENT_AVERAGE, 0);
        int propChargeCounter = queryIntPropSafe(BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER, -1);
        int propCapacity = queryIntPropSafe(BatteryManager.BATTERY_PROPERTY_CAPACITY, -1);
        int propStatus = queryIntPropSafe(
                BatteryManager.BATTERY_PROPERTY_STATUS, BatteryManager.BATTERY_STATUS_UNKNOWN);
        long energyCounterNwh = queryLongPropSafe(
                BatteryManager.BATTERY_PROPERTY_ENERGY_COUNTER, -1L);
        long chargeTimeRemainingMs = queryChargeTimeRemainingMsSafe();

        boolean snapPresent;
        int snapLevel;
        int snapScale;
        int snapStatus;
        int snapPlugged;
        int snapHealth;
        int snapVoltageMv;
        int snapTempDeciC;
        String snapTech;
        int snapChargeCounterUah;
        int snapMaxCapUah;
        int snapDesignCapUah;
        int snapCycles;
        boolean snapLowBattery;
        long snapUpdateSec;

        synchronized (lock) {
            snapPresent = present;
            snapLevel = level;
            snapScale = scale > 0 ? scale : 100;
            snapStatus = status != BatteryManager.BATTERY_STATUS_UNKNOWN ? status : propStatus;
            snapPlugged = plugged;
            snapHealth = health;
            snapVoltageMv = voltageMv;
            snapTempDeciC = temperatureDeciC;
            snapTech = technology != null ? technology : "Li-ion";
            snapChargeCounterUah = propChargeCounter > 0 ? propChargeCounter : chargeCounterUah;
            snapMaxCapUah = maxCapacityUah;
            snapDesignCapUah = designCapacityUah;
            snapCycles = cycleCount;
            snapLowBattery = lowBattery;
            snapUpdateSec = lastUpdateSec > 0L ? lastUpdateSec : (System.currentTimeMillis() / 1000L);
        }

        double percentage;
        if (snapLevel >= 0 && snapScale > 0) {
            percentage = Math.max(0.0, Math.min(100.0, (snapLevel * 100.0) / snapScale));
        } else if (propCapacity >= 0) {
            percentage = Math.max(0.0, Math.min(100.0, (double) propCapacity));
            snapLevel = propCapacity;
            snapScale = 100;
        } else {
            percentage = 0.0;
        }

        boolean acOnline = (snapPlugged & BatteryManager.BATTERY_PLUGGED_AC) != 0;
        boolean usbOnline = (snapPlugged & BatteryManager.BATTERY_PLUGGED_USB) != 0;
        boolean wirelessOnline = (snapPlugged & BatteryManager.BATTERY_PLUGGED_WIRELESS) != 0;
        boolean dockOnline = (snapPlugged & BatteryManager.BATTERY_PLUGGED_DOCK) != 0;
        boolean onBattery = snapPlugged == 0;

        JSONObject out = new JSONObject();
        out.put("ok", true);
        out.put("present", snapPresent);
        out.put("percentage", Math.round(percentage * 10.0) / 10.0);
        out.put("level", Math.max(0, snapLevel));
        out.put("scale", snapScale);
        out.put("status", snapStatus);
        out.put("statusName", statusToName(snapStatus));
        out.put("plugged", snapPlugged);
        out.put("acOnline", acOnline);
        out.put("usbOnline", usbOnline);
        out.put("wirelessOnline", wirelessOnline);
        out.put("dockOnline", dockOnline);
        out.put("onBattery", onBattery);
        out.put("lowBattery", snapLowBattery);
        out.put("health", snapHealth);
        out.put("voltageMv", snapVoltageMv);
        out.put("temperatureC", snapTempDeciC / 10.0);
        out.put("technology", snapTech);
        out.put("chargeCounterUah", snapChargeCounterUah);
        out.put("maxCapacityUah", snapMaxCapUah);
        out.put("designCapacityUah", snapDesignCapUah);
        out.put("currentNowUa", currentNowUa);
        out.put("currentAverageUa", currentAvgUa);
        out.put("energyCounterNwh", energyCounterNwh);
        out.put("chargeTimeRemainingMs", chargeTimeRemainingMs);
        out.put("cycleCount", snapCycles);
        out.put("updateTimeSec", snapUpdateSec);
        return out;
    }
}
