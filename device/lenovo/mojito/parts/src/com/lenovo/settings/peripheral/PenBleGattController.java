/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.lenovo.settings.peripheral;

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattDescriptor;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothHidHost;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.BluetoothStatusCodes;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.os.UserHandle;
import android.text.TextUtils;
import android.util.Log;

import androidx.preference.PreferenceManager;

import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.HashSet;
import java.util.Locale;
import java.util.Set;
import java.util.UUID;

/**
 * Persistent BLE GATT client for Lenovo Tab Pen Pro 2 ({@code 17EF:622E}) and compatible
 * Lenovo Bluetooth styluses, implementing the verified stock ZUXOS 2.5.10.076 protocol:
 * <ul>
 *   <li>Strictly gates GATT connection, discovery, and writes on
 *       {@link BluetoothDevice#BOND_BONDED} to avoid pre-bond unencrypted link races.</li>
 *   <li>Battery Service {@code 0000180F} / {@code 00002A19} (Battery Level notify + read) and
 *       {@code 00002A1A} (Battery Power State notify + read).</li>
 *   <li>Lenovo Pen Common Service {@code 0000FE40-CC7A-482A-984A-7F2ED5B3E512} /
 *       {@code 0000FE41-CC7A-482A-984A-7F2ED5B3E512} using {@code WRITE_TYPE_DEFAULT (2)}:
 *       active info flag, wakeup report, screen ON/OFF sync, detach wakeup, full-dock sleep,
 *       gesture enable, motion ACK echoes, and TP mode sync ({@code "0700" + hex}).</li>
 *   <li>Tab Pen Pro 2 Linear Motor Haptic Service {@code 00000000-000f-11e1-9ab4-0002a5d5c51b}:
 *       <ul>
 *         <li>{@code 0000000e} ({@code SWITCH}, {@code WRITE_TYPE_DEFAULT}): {@code [0x01]} / {@code [0x00]}</li>
 *         <li>{@code 0000000a} ({@code INF_NOTIFY}, CCCD {@code 0x2902})</li>
 *         <li>{@code 00000006} ({@code CON}, {@code WRITE_TYPE_NO_RESPONSE} + single-slot coalescing):
 *             4-byte {@code [waveformId, level, startFriction, toolFlag]}</li>
 *         <li>{@code 00000008} ({@code IMP}, {@code WRITE_TYPE_DEFAULT}):
 *             6-byte {@code [effectId, level, repeatLo, repeatHi, 0, 0]}</li>
 *         <li>{@code 00000002} ({@code REQ_INF}, {@code WRITE_TYPE_DEFAULT}): {@code [0x01]}</li>
 *       </ul>
 *   </li>
 *   <li>Recovers cleanly from Android 17 {@code BluetoothGatt.writeDescriptor()} {@code mDeviceBusy}
 *       lockouts or op timeouts via {@link #closeGatt()} + bounded reconnect.</li>
 * </ul>
 */
public final class PenBleGattController {

    private static final String TAG = "LenovoPenBleGatt";

    private static final String PREF_KNOWN_PEN_MACS = "stylus_known_bt_macs";
    private static final String ZERO_MAC = "00:00:00:00:00:00";

    private static final UUID UUID_BATTERY_SERVICE =
            UUID.fromString("0000180F-0000-1000-8000-00805F9B34FB");
    private static final UUID UUID_BATTERY_LEVEL =
            UUID.fromString("00002A19-0000-1000-8000-00805F9B34FB");
    private static final UUID UUID_BATTERY_POWER_STATE =
            UUID.fromString("00002A1A-0000-1000-8000-00805F9B34FB");

    private static final UUID UUID_PEN_COMMON_SERVICE =
            UUID.fromString("0000FE40-CC7A-482A-984A-7F2ED5B3E512");
    private static final UUID UUID_PEN_COMMON_CHAR =
            UUID.fromString("0000FE41-CC7A-482A-984A-7F2ED5B3E512");

    // Stock ZUXOS 2.5.10.076 Tab Pen Pro 2 ("Parker") Linear Motor Haptic Service
    private static final UUID UUID_HAPTIC_SERVICE =
            UUID.fromString("00000000-000F-11E1-9AB4-0002A5D5C51B");
    private static final UUID UUID_HAPTIC_SWITCH =
            UUID.fromString("0000000E-000F-11E1-9AB4-0002A5D5C51B");
    private static final UUID UUID_HAPTIC_CON =
            UUID.fromString("00000006-000F-11E1-9AB4-0002A5D5C51B");
    private static final UUID UUID_HAPTIC_IMP =
            UUID.fromString("00000008-000F-11E1-9AB4-0002A5D5C51B");
    private static final UUID UUID_HAPTIC_REQ_INF =
            UUID.fromString("00000002-000F-11E1-9AB4-0002A5D5C51B");
    private static final UUID UUID_HAPTIC_INF_NOTIFY =
            UUID.fromString("0000000A-000F-11E1-9AB4-0002A5D5C51B");

    private static final UUID UUID_CCCD =
            UUID.fromString("00002902-0000-1000-8000-00805F9B34FB");

    // Stock ZUXOS 2.5.10.076 Tab Pen Pro 2 (PEN_TYPE_PARKER_2=4) 0xFE41 commands
    private static final byte[] CMD_ACTIVE_INFO_FLAG = new byte[] {0x03, 0x01, 0x01, 0x01};
    private static final byte[] CMD_SCREEN_ON = new byte[] {0x05, 0x02, 0x00};
    private static final byte[] CMD_SCREEN_OFF = new byte[] {0x05, 0x01, 0x00};
    private static final byte[] CMD_DETACH_WAKEUP = new byte[] {0x05, 0x05};
    private static final byte[] CMD_FULL_DOCK_SLEEP = new byte[] {0x05, 0x03};
    private static final byte[] CMD_LEGION_WAKEUP_REPORT = new byte[] {0x05, 0x07, 0x01};
    // Enable doubleTap (0x02) + slide (0x0C) + squeeze (0x10) + tail (0x20) = 0x3E
    private static final byte[] CMD_TOUCHFILM_ENABLE_ALL = new byte[] {0x08, 0x06, 0x3E};
    private static final byte[] CMD_ACK_MOVE = new byte[] {0x0A, 0x01};
    private static final byte[] CMD_ACK_STILL = new byte[] {0x0A, 0x00};

    private static final byte[] CMD_HAPTIC_SWITCH_ON = new byte[] {0x01};
    private static final byte[] CMD_HAPTIC_SWITCH_OFF = new byte[] {0x00};
    private static final byte[] CMD_HAPTIC_REQ_INF = new byte[] {0x01};

    private static final long POST_DISCOVERY_DELAY_MS = 150L;
    private static final long OP_TIMEOUT_MS = 3500L;
    private static final long OP_RETRY_DELAY_MS = 200L;
    private static final long DETACH_WAKE_RETRY_MS = 250L;
    private static final long WEDGE_RECONNECT_DELAY_MS = 1000L;
    private static final int MAX_WEDGE_RECOVERIES = 3;
    private static final int HAPTIC_SWITCH_RETRIES = 5;

    public interface Listener {
        void onBtStylusConnectionChanged(boolean connected, String penName, int batteryPct,
                boolean silent);
        void onBleBatteryLevelUpdated(String penName, int batteryPct);
        void onPenMotionChanged(boolean moving);
        void onHapticGattReadyChanged(boolean ready);
    }

    private enum OpType {
        ENABLE_NOTIFY,
        READ_CHAR,
        WRITE_CHAR
    }

    private static final class GattOp {
        final OpType type;
        final BluetoothGattCharacteristic characteristic;
        final byte[] payload;
        final String label;
        final int retriesLeft;
        final int explicitWriteType; // -1 = auto

        GattOp(OpType type, BluetoothGattCharacteristic ch, byte[] payload, String label,
                int retriesLeft) {
            this(type, ch, payload, label, retriesLeft, -1);
        }

        GattOp(OpType type, BluetoothGattCharacteristic ch, byte[] payload, String label,
                int retriesLeft, int explicitWriteType) {
            this.type = type;
            this.characteristic = ch;
            this.payload = payload;
            this.label = label;
            this.retriesLeft = retriesLeft;
            this.explicitWriteType = explicitWriteType;
        }

        GattOp withDecrementedRetry() {
            return new GattOp(type, characteristic, payload, label, retriesLeft - 1,
                    explicitWriteType);
        }
    }

    private final Context mContext;
    private final Handler mHandler;
    private final SharedPreferences mPrefs;
    private final PowerManager mPowerManager;
    private final Listener mListener;
    private final ArrayDeque<GattOp> mOpQueue = new ArrayDeque<>();

    private boolean mStarted;
    private boolean mScreenOn = true;
    private boolean mWirelessDocked;
    private boolean mHapticMasterEnabled = true;
    private boolean mDesiredHighPriority;
    private Boolean mAppliedHighPriority;
    private boolean mBtAclConnected;
    private boolean mGattConnected;
    private boolean mServicesReady;
    private boolean mHapticReadyReported;
    private boolean mOpInFlight;
    private GattOp mCurrentOp;
    private byte[] mPendingContinuousPayload;
    private String mCachedTpInfoHex;
    private int mWedgeRecoveryCount;
    private String mActiveMac;
    private String mConnectedPenName;
    private int mLiveBatteryPct = -1; // strictly 1..100 when valid, else -1

    private BluetoothDevice mActiveDevice;
    private BluetoothGatt mGatt;
    private BluetoothGattCharacteristic mCommonChar;
    private BluetoothGattCharacteristic mBatteryLevelChar;
    private BluetoothGattCharacteristic mBatteryStateChar;
    private BluetoothGattCharacteristic mHapticSwitchChar;
    private BluetoothGattCharacteristic mHapticConChar;
    private BluetoothGattCharacteristic mHapticImpChar;
    private BluetoothGattCharacteristic mHapticReqInfChar;
    private BluetoothGattCharacteristic mHapticInfNotifyChar;

    private final Runnable mOpWatchdog = () -> {
        if (mOpInFlight) {
            String label = (mCurrentOp != null) ? mCurrentOp.label : "unknown";
            recoverWedgedGatt("op timeout (" + label + ")");
        }
    };

    private final Runnable mPostDiscoveryInitRunnable = this::enqueuePostDiscoveryInit;

    private final Runnable mWedgeReconnectRunnable = () -> {
        if (!mStarted) {
            return;
        }
        Log.i(TAG, "Reconnecting BLE GATT after recovery (attempt " + mWedgeRecoveryCount + ")");
        if (mActiveDevice != null
                && safeGetBondState(mActiveDevice) == BluetoothDevice.BOND_BONDED) {
            ensureGattConnected(mActiveDevice);
        } else {
            connectBondedStylusIfPresent();
        }
    };

    private final BroadcastReceiver mBtReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            if (intent == null || intent.getAction() == null) {
                return;
            }
            String action = intent.getAction();
            if (BluetoothAdapter.ACTION_STATE_CHANGED.equals(action)) {
                int state = intent.getIntExtra(BluetoothAdapter.EXTRA_STATE, BluetoothAdapter.ERROR);
                if (state == BluetoothAdapter.STATE_ON) {
                    mWedgeRecoveryCount = 0;
                    mHandler.postDelayed(PenBleGattController.this::connectBondedStylusIfPresent,
                            500L);
                } else if (state == BluetoothAdapter.STATE_OFF
                        || state == BluetoothAdapter.STATE_TURNING_OFF) {
                    handleDisconnectedState(true);
                }
                return;
            }

            BluetoothDevice device = intent.getParcelableExtra(
                    BluetoothDevice.EXTRA_DEVICE, BluetoothDevice.class);
            if (device == null || !isLenovoStylusDevice(device)) {
                return;
            }
            rememberStylusMac(device.getAddress());
            String name = resolvePenName(device);
            int bondState = safeGetBondState(device);

            if (BluetoothDevice.ACTION_ACL_CONNECTED.equals(action)) {
                mActiveDevice = device;
                mActiveMac = device.getAddress();
                mConnectedPenName = name;
                boolean wasConnected = mBtAclConnected;
                mBtAclConnected = true;
                int fallbackLevel = safeGetDeviceBatteryLevel(device);
                if (fallbackLevel > 0) {
                    mLiveBatteryPct = fallbackLevel;
                }
                if (bondState == BluetoothDevice.BOND_BONDED) {
                    ensureGattConnected(device);
                } else {
                    Log.i(TAG, "ACL connected for unbonded stylus " + mActiveMac
                            + " (bondState=" + bondState + "); deferring GATT until BOND_BONDED");
                }
                if (!wasConnected && mListener != null) {
                    mListener.onBtStylusConnectionChanged(true, name, mLiveBatteryPct, false);
                }
            } else if (BluetoothDevice.ACTION_ACL_DISCONNECTED.equals(action)) {
                if (mActiveMac == null || mActiveMac.equalsIgnoreCase(device.getAddress())) {
                    boolean wasConnected = mBtAclConnected;
                    mBtAclConnected = false;
                    mGattConnected = false;
                    mServicesReady = false;
                    mAppliedHighPriority = null;
                    clearOpQueue();
                    notifyHapticGattReady(false);
                    if (wasConnected && mListener != null) {
                        mListener.onBtStylusConnectionChanged(false, name, mLiveBatteryPct, false);
                    }
                }
            } else if (BluetoothDevice.ACTION_BOND_STATE_CHANGED.equals(action)) {
                int newBond = intent.getIntExtra(
                        BluetoothDevice.EXTRA_BOND_STATE, BluetoothDevice.BOND_NONE);
                if (newBond == BluetoothDevice.BOND_BONDED) {
                    Log.i(TAG, "Stylus BOND_BONDED " + device.getAddress()
                            + "; starting encrypted BLE GATT discovery");
                    mActiveDevice = device;
                    mActiveMac = device.getAddress();
                    mConnectedPenName = name;
                    mWedgeRecoveryCount = 0;
                    if (mGatt != null && mGattConnected) {
                        mServicesReady = false;
                        clearOpQueue();
                        try {
                            mGatt.discoverServices();
                        } catch (RuntimeException e) {
                            Log.w(TAG, "Post-bond discoverServices threw", e);
                            recoverWedgedGatt("post-bond discoverServices threw");
                        }
                    } else {
                        ensureGattConnected(device);
                    }
                } else if (newBond == BluetoothDevice.BOND_NONE
                        && mActiveMac != null
                        && mActiveMac.equalsIgnoreCase(device.getAddress())) {
                    Log.i(TAG, "Stylus unbonded " + device.getAddress() + "; closing BLE GATT");
                    handleDisconnectedState(true);
                }
            } else if (BluetoothHidHost.ACTION_CONNECTION_STATE_CHANGED.equals(action)) {
                int hidState = intent.getIntExtra(
                        BluetoothProfile.EXTRA_STATE, BluetoothProfile.STATE_DISCONNECTED);
                if (hidState == BluetoothProfile.STATE_CONNECTED) {
                    Log.i(TAG, "HID HOGP connected for stylus " + device.getAddress());
                    mActiveDevice = device;
                    mActiveMac = device.getAddress();
                    mConnectedPenName = name;
                    boolean wasConnected = mBtAclConnected;
                    mBtAclConnected = true;
                    if (bondState == BluetoothDevice.BOND_BONDED) {
                        ensureGattConnected(device);
                    }
                    if (!wasConnected && mListener != null) {
                        mListener.onBtStylusConnectionChanged(true, name, mLiveBatteryPct, false);
                    }
                    if (mServicesReady && mCommonChar != null && !mWirelessDocked) {
                        enqueueCommonCmd(CMD_DETACH_WAKEUP, "hid-connect-wakeup");
                    }
                } else if (hidState == BluetoothProfile.STATE_DISCONNECTED
                        && (mActiveMac == null
                                || mActiveMac.equalsIgnoreCase(device.getAddress()))
                        && !mGattConnected) {
                    boolean wasConnected = mBtAclConnected;
                    mBtAclConnected = false;
                    if (wasConnected && mListener != null) {
                        mListener.onBtStylusConnectionChanged(false, name, mLiveBatteryPct, false);
                    }
                }
            } else if (BluetoothDevice.ACTION_BATTERY_LEVEL_CHANGED.equals(action)) {
                int level = intent.getIntExtra(BluetoothDevice.EXTRA_BATTERY_LEVEL, -1);
                if (level > 0 && level <= 100) {
                    mConnectedPenName = name;
                    updateLiveBattery(name, level);
                }
            }
        }
    };

    private final BluetoothGattCallback mGattCallback = new BluetoothGattCallback() {
        @Override
        public void onConnectionStateChange(BluetoothGatt gatt, int status, int newState) {
            mHandler.post(() -> {
                if (gatt != mGatt) {
                    try {
                        gatt.close();
                    } catch (RuntimeException ignored) {
                        // Stale GATT instance
                    }
                    return;
                }
                if (newState == BluetoothProfile.STATE_CONNECTED) {
                    Log.i(TAG, "BLE GATT connected to stylus " + mActiveMac
                            + " (status=" + status + ")");
                    mGattConnected = true;
                    mAppliedHighPriority = null;
                    boolean wasConnected = mBtAclConnected;
                    mBtAclConnected = true;
                    mServicesReady = false;
                    clearOpQueue();
                    applyConnectionPriorityIfNeeded();
                    BluetoothDevice dev = gatt.getDevice();
                    if (safeGetBondState(dev) == BluetoothDevice.BOND_BONDED) {
                        try {
                            gatt.discoverServices();
                        } catch (RuntimeException e) {
                            Log.w(TAG, "discoverServices failed", e);
                        }
                    } else {
                        Log.i(TAG, "GATT connected pre-bond; waiting for BOND_BONDED before "
                                + "service discovery");
                    }
                    if (!wasConnected && mListener != null) {
                        mListener.onBtStylusConnectionChanged(
                                true, getConnectedPenName(), getLiveBatteryLevel(), false);
                    }
                } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
                    Log.i(TAG, "BLE GATT disconnected (status=" + status + ")");
                    mGattConnected = false;
                    mServicesReady = false;
                    mAppliedHighPriority = null;
                    clearCharacteristics();
                    clearOpQueue();
                    notifyHapticGattReady(false);
                }
            });
        }

        @Override
        public void onServicesDiscovered(BluetoothGatt gatt, int status) {
            mHandler.post(() -> {
                if (gatt != mGatt) {
                    return;
                }
                if (status != BluetoothGatt.GATT_SUCCESS) {
                    Log.w(TAG, "onServicesDiscovered failed status=" + status);
                    return;
                }
                if (safeGetBondState(gatt.getDevice()) != BluetoothDevice.BOND_BONDED) {
                    Log.i(TAG, "Ignoring pre-bond onServicesDiscovered; waiting for BOND_BONDED");
                    return;
                }
                BluetoothGattService battSvc = gatt.getService(UUID_BATTERY_SERVICE);
                mBatteryLevelChar = (battSvc != null)
                        ? battSvc.getCharacteristic(UUID_BATTERY_LEVEL) : null;
                mBatteryStateChar = (battSvc != null)
                        ? battSvc.getCharacteristic(UUID_BATTERY_POWER_STATE) : null;

                BluetoothGattService penSvc = gatt.getService(UUID_PEN_COMMON_SERVICE);
                mCommonChar = (penSvc != null)
                        ? penSvc.getCharacteristic(UUID_PEN_COMMON_CHAR) : null;

                BluetoothGattService hapticSvc = gatt.getService(UUID_HAPTIC_SERVICE);
                mHapticSwitchChar = (hapticSvc != null)
                        ? hapticSvc.getCharacteristic(UUID_HAPTIC_SWITCH) : null;
                mHapticConChar = (hapticSvc != null)
                        ? hapticSvc.getCharacteristic(UUID_HAPTIC_CON) : null;
                mHapticImpChar = (hapticSvc != null)
                        ? hapticSvc.getCharacteristic(UUID_HAPTIC_IMP) : null;
                mHapticReqInfChar = (hapticSvc != null)
                        ? hapticSvc.getCharacteristic(UUID_HAPTIC_REQ_INF) : null;
                mHapticInfNotifyChar = (hapticSvc != null)
                        ? hapticSvc.getCharacteristic(UUID_HAPTIC_INF_NOTIFY) : null;

                mServicesReady = true;
                mWedgeRecoveryCount = 0;
                boolean hapticReady = isHapticGattReady();
                Log.i(TAG, "GATT services ready: battery=" + (mBatteryLevelChar != null)
                        + " battState=" + (mBatteryStateChar != null)
                        + " commonFE41=" + (mCommonChar != null)
                        + " hapticSvc=" + hapticReady
                        + " (sw=" + (mHapticSwitchChar != null)
                        + ", con=" + (mHapticConChar != null)
                        + ", imp=" + (mHapticImpChar != null)
                        + ", inf=" + (mHapticInfNotifyChar != null) + ")"
                        + " (docked=" + mWirelessDocked + ", screenOn=" + mScreenOn + ")");

                applyConnectionPriorityIfNeeded();
                notifyHapticGattReady(hapticReady);

                // Stock waits 150ms after service discovery before subscribing & writing 0xFE41/haptics.
                mHandler.removeCallbacks(mPostDiscoveryInitRunnable);
                mHandler.postDelayed(mPostDiscoveryInitRunnable, POST_DISCOVERY_DELAY_MS);
            });
        }

        @Override
        public void onDescriptorWrite(BluetoothGatt gatt, BluetoothGattDescriptor descriptor,
                int status) {
            mHandler.post(() -> {
                if (gatt != mGatt) {
                    return;
                }
                String charUuid = (descriptor != null && descriptor.getCharacteristic() != null)
                        ? shortUuid(descriptor.getCharacteristic().getUuid()) : "null";
                GattOp finished = mCurrentOp;
                String label = (finished != null) ? finished.label : "descriptor";
                if (status == BluetoothGatt.GATT_SUCCESS) {
                    Log.i(TAG, "GATT descriptorWrite OK: " + label + " char=" + charUuid);
                    finishOp(false);
                } else {
                    Log.w(TAG, "GATT descriptorWrite FAILED: " + label + " char=" + charUuid
                            + " status=" + status);
                    finishOp(true);
                }
            });
        }

        @Override
        public void onCharacteristicRead(BluetoothGatt gatt,
                BluetoothGattCharacteristic characteristic, byte[] value, int status) {
            mHandler.post(() -> {
                if (gatt != mGatt) {
                    return;
                }
                UUID uuid = (characteristic != null) ? characteristic.getUuid() : null;
                if (status == BluetoothGatt.GATT_SUCCESS && value != null && value.length > 0) {
                    Log.i(TAG, "GATT charRead OK: uuid=" + shortUuid(uuid)
                            + " payload=[" + bytesToHex(value) + "]");
                    if (UUID_BATTERY_LEVEL.equals(uuid)) {
                        int pct = value[0] & 0xFF;
                        if (pct > 0 && pct <= 100) {
                            updateLiveBattery(getConnectedPenName(), pct);
                        }
                    }
                } else {
                    Log.w(TAG, "GATT charRead FAILED: uuid=" + shortUuid(uuid)
                            + " status=" + status);
                }
                finishOp(false);
            });
        }

        @Override
        public void onCharacteristicWrite(BluetoothGatt gatt,
                BluetoothGattCharacteristic characteristic, int status) {
            mHandler.post(() -> {
                if (gatt != mGatt) {
                    return;
                }
                UUID uuid = (characteristic != null) ? characteristic.getUuid() : null;
                GattOp finished = mCurrentOp;
                String label = (finished != null) ? finished.label : "write";
                String hex = (finished != null) ? bytesToHex(finished.payload) : "";
                if (status == BluetoothGatt.GATT_SUCCESS) {
                    Log.i(TAG, "GATT charWrite OK: " + label + " uuid=" + shortUuid(uuid)
                            + " payload=[" + hex + "]");
                    finishOp(false);
                } else {
                    Log.w(TAG, "GATT charWrite FAILED: " + label + " uuid=" + shortUuid(uuid)
                            + " payload=[" + hex + "] status=" + status);
                    finishOp(true);
                }
            });
        }

        @Override
        public void onCharacteristicChanged(BluetoothGatt gatt,
                BluetoothGattCharacteristic characteristic, byte[] value) {
            mHandler.post(() -> {
                if (gatt != mGatt || value == null || value.length == 0) {
                    return;
                }
                UUID uuid = (characteristic != null) ? characteristic.getUuid() : null;
                Log.i(TAG, "GATT notify: uuid=" + shortUuid(uuid)
                        + " payload=[" + bytesToHex(value) + "]");
                if (UUID_BATTERY_LEVEL.equals(uuid)) {
                    int pct = value[0] & 0xFF;
                    if (pct > 0 && pct <= 100) {
                        updateLiveBattery(getConnectedPenName(), pct);
                    }
                } else if (UUID_PEN_COMMON_CHAR.equals(uuid)) {
                    handleCommonNotification(value);
                }
            });
        }
    };

    public PenBleGattController(Context context, Listener listener) {
        mContext = context.getApplicationContext();
        mHandler = new Handler(Looper.getMainLooper());
        mPrefs = PreferenceManager.getDefaultSharedPreferences(mContext);
        mPowerManager = mContext.getSystemService(PowerManager.class);
        mListener = listener;
        mScreenOn = (mPowerManager == null) || mPowerManager.isInteractive();
    }

    public void start() {
        if (mStarted) {
            return;
        }
        mStarted = true;

        IntentFilter filter = new IntentFilter();
        filter.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_ACL_CONNECTED);
        filter.addAction(BluetoothDevice.ACTION_ACL_DISCONNECTED);
        filter.addAction(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_BATTERY_LEVEL_CHANGED);
        filter.addAction(BluetoothHidHost.ACTION_CONNECTION_STATE_CHANGED);
        mContext.registerReceiverAsUser(mBtReceiver, UserHandle.ALL, filter, null, mHandler);

        mHandler.post(this::connectBondedStylusIfPresent);
    }

    public void stop() {
        if (!mStarted) {
            return;
        }
        mStarted = false;
        mHandler.removeCallbacksAndMessages(null);
        try {
            mContext.unregisterReceiver(mBtReceiver);
        } catch (IllegalArgumentException ignored) {
            // No-op
        }
        closeGatt();
    }

    public boolean isBtStylusConnected() {
        return mBtAclConnected || mGattConnected;
    }

    public boolean isGattConnected() {
        return mGattConnected && mServicesReady;
    }

    public boolean isHapticGattReady() {
        return mGattConnected && mServicesReady
                && mHapticSwitchChar != null && mHapticConChar != null;
    }

    public String getConnectedPenName() {
        return mConnectedPenName;
    }

    /** Returns live BLE battery strictly in 1..100, or -1 if unavailable. Never returns 0. */
    public int getLiveBatteryLevel() {
        if (mLiveBatteryPct > 0 && mLiveBatteryPct <= 100) {
            return mLiveBatteryPct;
        }
        if (mActiveDevice != null) {
            int level = safeGetDeviceBatteryLevel(mActiveDevice);
            if (level > 0 && level <= 100) {
                mLiveBatteryPct = level;
                return level;
            }
        }
        return -1;
    }

    public void setWirelessDocked(boolean docked) {
        mHandler.post(() -> mWirelessDocked = docked);
    }

    public void setWritingConnectionPriority(boolean high) {
        mHandler.post(() -> {
            mDesiredHighPriority = high;
            applyConnectionPriorityIfNeeded();
        });
    }

    public void setHapticMasterEnabled(boolean enabled) {
        mHandler.post(() -> {
            mHapticMasterEnabled = enabled;
            if (mServicesReady && mHapticSwitchChar != null) {
                enqueueOp(new GattOp(
                        OpType.WRITE_CHAR,
                        mHapticSwitchChar,
                        enabled ? CMD_HAPTIC_SWITCH_ON : CMD_HAPTIC_SWITCH_OFF,
                        enabled ? "haptic-switch-on" : "haptic-switch-off",
                        HAPTIC_SWITCH_RETRIES,
                        BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT));
            }
        });
    }

    /**
     * Writes 4-byte continuous writing texture {@code [waveformId, level, startFriction, toolFlag]}
     * to {@code 00000006} ({@code CON}) using {@code WRITE_TYPE_NO_RESPONSE} and single-slot
     * coalescing (latest update wins).
     */
    public boolean writeHapticContinuous(int waveformId, int level, int startFriction,
            int toolFlag) {
        if (!isHapticGattReady()) {
            return false;
        }
        final byte[] payload = new byte[] {
                (byte) (waveformId & 0xFF),
                (byte) (level & 0xFF),
                (byte) (startFriction & 0xFF),
                (byte) (toolFlag & 0xFF)
        };
        mHandler.post(() -> {
            if (!isHapticGattReady()) {
                return;
            }
            mPendingContinuousPayload = payload;
            drainQueueLocked();
        });
        return true;
    }

    public boolean stopHapticContinuous() {
        return writeHapticContinuous(0, 0, 0, 0);
    }

    /**
     * Writes 6-byte discrete impact effect {@code [effectId, level, repeatLo, repeatHi, 0, 0]}
     * to {@code 00000008} ({@code IMP}) using {@code WRITE_TYPE_DEFAULT}.
     */
    public boolean writeHapticImpact(int effectId, int level, int repeatCount) {
        if (!isHapticGattReady() || mHapticImpChar == null) {
            return false;
        }
        final int rep = Math.max(1, Math.min(10, repeatCount));
        final byte[] payload = new byte[] {
                (byte) (effectId & 0xFF),
                (byte) (level & 0xFF),
                (byte) (rep & 0xFF),
                (byte) ((rep >> 8) & 0xFF),
                0x00,
                0x00
        };
        mHandler.post(() -> {
            if (!isHapticGattReady() || mHapticImpChar == null) {
                return;
            }
            enqueueOp(new GattOp(
                    OpType.WRITE_CHAR,
                    mHapticImpChar,
                    payload,
                    "haptic-imp-" + effectId,
                    1,
                    BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT));
        });
        return true;
    }

    public void requestHapticInfo() {
        mHandler.post(() -> {
            if (mServicesReady && mHapticReqInfChar != null) {
                enqueueOp(new GattOp(
                        OpType.WRITE_CHAR,
                        mHapticReqInfChar,
                        CMD_HAPTIC_REQ_INF,
                        "haptic-req-inf",
                        1,
                        BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT));
            }
        });
    }

    /**
     * Forwards kernel {@code TYPE=TP TOUCH_INFORMATION=<hex>} to {@code 0000FE41} as 6 ASCII
     * bytes {@code ("0700" + hex).getBytes(US_ASCII)}, matching stock
     * {@code ZuiPenHapticPolicy.setCurTpCmdToStylusForHaptic()}.
     */
    public void sendTouchInformation(String hexByte) {
        if (TextUtils.isEmpty(hexByte)) {
            return;
        }
        String norm = hexByte.trim().toLowerCase(Locale.US);
        if (norm.length() == 1) {
            norm = "0" + norm;
        }
        final String finalHex = norm;
        mHandler.post(() -> {
            mCachedTpInfoHex = finalHex;
            if (mServicesReady && mCommonChar != null) {
                byte[] ascii = ("0700" + finalHex).getBytes(StandardCharsets.US_ASCII);
                enqueueCommonCmd(ascii, "tp-info-" + finalHex);
            }
        });
    }

    public void onLearnedPenMac(String mac) {
        if (TextUtils.isEmpty(mac) || ZERO_MAC.equals(mac)) {
            return;
        }
        String norm = mac.trim().toUpperCase(Locale.US);
        rememberStylusMac(norm);
        mHandler.post(() -> {
            if (!mStarted) {
                return;
            }
            if (mGatt != null && norm.equalsIgnoreCase(mActiveMac)) {
                return;
            }
            BluetoothAdapter adapter = BluetoothAdapter.getDefaultAdapter();
            if (adapter == null || !adapter.isEnabled()) {
                return;
            }
            try {
                BluetoothDevice dev = adapter.getRemoteDevice(norm);
                if (dev != null && safeGetBondState(dev) == BluetoothDevice.BOND_BONDED) {
                    mActiveDevice = dev;
                    mActiveMac = norm;
                    mConnectedPenName = resolvePenName(dev);
                    ensureGattConnected(dev);
                }
            } catch (IllegalArgumentException | SecurityException e) {
                Log.w(TAG, "Unable to resolve learned stylus MAC " + norm, e);
            }
        });
    }

    public void onScreenOn() {
        mHandler.post(() -> {
            mScreenOn = true;
            if (mServicesReady && mCommonChar != null) {
                enqueueCommonCmd(CMD_SCREEN_ON, "screen-on");
                enqueueCommonCmd(CMD_LEGION_WAKEUP_REPORT, "legion-wakeup-report");
                enqueueCommonCmd(CMD_TOUCHFILM_ENABLE_ALL, "touchfilm-enable");
            } else {
                connectBondedStylusIfPresent();
            }
        });
    }

    public void onScreenOff() {
        mHandler.post(() -> {
            mScreenOn = false;
            if (mServicesReady && mCommonChar != null) {
                enqueueCommonCmd(CMD_SCREEN_OFF, "screen-off");
            }
        });
    }

    public void onMagneticDetach() {
        mHandler.post(() -> {
            mWirelessDocked = false;
            if (mServicesReady && mCommonChar != null) {
                enqueueCommonCmd(CMD_DETACH_WAKEUP, "detach-wakeup");
                // Re-assert screen-on + gesture enable shortly after wake so pen RF activates fast.
                mHandler.postDelayed(() -> {
                    if (mStarted && mServicesReady && mCommonChar != null && !mWirelessDocked) {
                        enqueueCommonCmd(CMD_DETACH_WAKEUP, "detach-wakeup-retry");
                        if (mScreenOn) {
                            enqueueCommonCmd(CMD_SCREEN_ON, "detach-screen-on");
                            enqueueCommonCmd(CMD_TOUCHFILM_ENABLE_ALL, "detach-touchfilm");
                        }
                    }
                }, DETACH_WAKE_RETRY_MS);
            } else {
                connectBondedStylusIfPresent();
            }
        });
    }

    public void onDockFull() {
        mHandler.post(() -> {
            mWirelessDocked = true;
            if (mServicesReady && mCommonChar != null) {
                enqueueCommonCmd(CMD_FULL_DOCK_SLEEP, "full-dock-sleep");
            }
        });
    }

    public void connectBondedStylusIfPresent() {
        if (!mStarted) {
            return;
        }
        BluetoothAdapter adapter = BluetoothAdapter.getDefaultAdapter();
        if (adapter == null || !adapter.isEnabled()) {
            return;
        }
        try {
            Set<BluetoothDevice> bonded = adapter.getBondedDevices();
            if (bonded == null) {
                return;
            }
            for (BluetoothDevice dev : bonded) {
                if (!isLenovoStylusDevice(dev)) {
                    continue;
                }
                rememberStylusMac(dev.getAddress());
                mActiveDevice = dev;
                mActiveMac = dev.getAddress();
                mConnectedPenName = resolvePenName(dev);
                boolean connectedNow = safeIsDeviceConnected(dev);
                int level = safeGetDeviceBatteryLevel(dev);
                if (level > 0) {
                    mLiveBatteryPct = level;
                }
                if (connectedNow && !mBtAclConnected) {
                    mBtAclConnected = true;
                    if (mListener != null) {
                        mListener.onBtStylusConnectionChanged(
                                true, mConnectedPenName, mLiveBatteryPct, true);
                    }
                }
                ensureGattConnected(dev);
                return;
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "Unable to inspect bonded Bluetooth devices for stylus", e);
        }
    }

    private void enqueuePostDiscoveryInit() {
        if (!mStarted || !mGattConnected || !mServicesReady) {
            return;
        }
        if (mBatteryLevelChar != null) {
            enqueueOp(new GattOp(OpType.ENABLE_NOTIFY, mBatteryLevelChar, null,
                    "notify-2A19", 1));
            enqueueOp(new GattOp(OpType.READ_CHAR, mBatteryLevelChar, null,
                    "read-2A19", 0));
        }
        if (mBatteryStateChar != null) {
            enqueueOp(new GattOp(OpType.ENABLE_NOTIFY, mBatteryStateChar, null,
                    "notify-2A1A", 1));
            enqueueOp(new GattOp(OpType.READ_CHAR, mBatteryStateChar, null,
                    "read-2A1A", 0));
        }
        if (mHapticInfNotifyChar != null) {
            enqueueOp(new GattOp(OpType.ENABLE_NOTIFY, mHapticInfNotifyChar, null,
                    "notify-haptic-000A", 1));
        }
        if (mHapticSwitchChar != null) {
            enqueueOp(new GattOp(
                    OpType.WRITE_CHAR,
                    mHapticSwitchChar,
                    mHapticMasterEnabled ? CMD_HAPTIC_SWITCH_ON : CMD_HAPTIC_SWITCH_OFF,
                    mHapticMasterEnabled ? "haptic-switch-on" : "haptic-switch-off",
                    HAPTIC_SWITCH_RETRIES,
                    BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT));
        }
        if (mCommonChar != null) {
            enqueueOp(new GattOp(OpType.ENABLE_NOTIFY, mCommonChar, null,
                    "notify-FE41", 1));
            enqueueCommonCmd(CMD_ACTIVE_INFO_FLAG, "active-info-flag");
            enqueueCommonCmd(CMD_LEGION_WAKEUP_REPORT, "legion-wakeup-report");
            enqueueCommonCmd(mScreenOn ? CMD_SCREEN_ON : CMD_SCREEN_OFF,
                    mScreenOn ? "screen-on" : "screen-off");
            enqueueCommonCmd(CMD_TOUCHFILM_ENABLE_ALL, "touchfilm-enable");
            if (mCachedTpInfoHex != null) {
                byte[] ascii = ("0700" + mCachedTpInfoHex).getBytes(StandardCharsets.US_ASCII);
                enqueueCommonCmd(ascii, "tp-info-cached-" + mCachedTpInfoHex);
            }
            if (!mWirelessDocked) {
                enqueueCommonCmd(CMD_DETACH_WAKEUP, "connect-detach-wakeup");
            }
        }
    }

    private void applyConnectionPriorityIfNeeded() {
        if (mGatt == null || !mGattConnected) {
            return;
        }
        if (mAppliedHighPriority != null && mAppliedHighPriority == mDesiredHighPriority) {
            return;
        }
        int priority = mDesiredHighPriority
                ? BluetoothGatt.CONNECTION_PRIORITY_HIGH
                : BluetoothGatt.CONNECTION_PRIORITY_BALANCED;
        try {
            boolean ok = mGatt.requestConnectionPriority(priority);
            if (ok) {
                mAppliedHighPriority = mDesiredHighPriority;
                Log.i(TAG, "GATT connection priority -> "
                        + (mDesiredHighPriority ? "HIGH" : "BALANCED"));
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "requestConnectionPriority failed", e);
        }
    }

    private void notifyHapticGattReady(boolean ready) {
        if (mHapticReadyReported == ready) {
            return;
        }
        mHapticReadyReported = ready;
        if (mListener != null) {
            mListener.onHapticGattReadyChanged(ready);
        }
    }

    private void clearCharacteristics() {
        mCommonChar = null;
        mBatteryLevelChar = null;
        mBatteryStateChar = null;
        mHapticSwitchChar = null;
        mHapticConChar = null;
        mHapticImpChar = null;
        mHapticReqInfChar = null;
        mHapticInfNotifyChar = null;
    }

    private void ensureGattConnected(BluetoothDevice device) {
        if (!mStarted || device == null) {
            return;
        }
        if (safeGetBondState(device) != BluetoothDevice.BOND_BONDED) {
            Log.i(TAG, "Skipping connectGatt for unbonded stylus " + device.getAddress());
            return;
        }
        String addr = device.getAddress();
        if (mGatt != null && addr != null && addr.equalsIgnoreCase(mActiveMac)) {
            if (!mGattConnected) {
                try {
                    mGatt.connect();
                } catch (RuntimeException e) {
                    Log.w(TAG, "GATT reconnect failed", e);
                }
            }
            return;
        }
        closeGatt();
        mActiveDevice = device;
        mActiveMac = addr;
        try {
            Log.i(TAG, "Opening persistent BLE GATT (autoConnect=true) to bonded stylus " + addr);
            mGatt = device.connectGatt(
                    mContext, /* autoConnect= */ true, mGattCallback, BluetoothDevice.TRANSPORT_LE);
        } catch (RuntimeException e) {
            Log.w(TAG, "Unable to open BLE GATT for stylus " + addr, e);
            mGatt = null;
        }
    }

    private void recoverWedgedGatt(String reason) {
        Log.w(TAG, "Recovering wedged BLE GATT client (" + reason + ")");
        closeGatt();
        if (!mStarted) {
            return;
        }
        if (mWedgeRecoveryCount >= MAX_WEDGE_RECOVERIES) {
            Log.w(TAG, "Reached max GATT recovery attempts (" + MAX_WEDGE_RECOVERIES
                    + "); waiting for next BT/dock/screen event");
            return;
        }
        mWedgeRecoveryCount++;
        mHandler.removeCallbacks(mWedgeReconnectRunnable);
        mHandler.postDelayed(mWedgeReconnectRunnable, WEDGE_RECONNECT_DELAY_MS);
    }

    private void handleDisconnectedState(boolean closeClient) {
        boolean wasConnected = mBtAclConnected || mGattConnected;
        String name = mConnectedPenName;
        mBtAclConnected = false;
        mGattConnected = false;
        mServicesReady = false;
        mAppliedHighPriority = null;
        clearOpQueue();
        if (closeClient) {
            closeGatt();
        } else {
            notifyHapticGattReady(false);
        }
        if (wasConnected && mListener != null) {
            mListener.onBtStylusConnectionChanged(false, name, mLiveBatteryPct, false);
        }
    }

    private void closeGatt() {
        mHandler.removeCallbacks(mWedgeReconnectRunnable);
        clearOpQueue();
        mGattConnected = false;
        mServicesReady = false;
        mAppliedHighPriority = null;
        clearCharacteristics();
        if (mGatt != null) {
            try {
                mGatt.close();
            } catch (RuntimeException ignored) {
                // No-op
            }
            mGatt = null;
        }
        notifyHapticGattReady(false);
    }

    private void enqueueCommonCmd(byte[] payload, String label) {
        if (mCommonChar == null) {
            return;
        }
        enqueueOp(new GattOp(OpType.WRITE_CHAR, mCommonChar, payload, label, 1,
                BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT));
    }

    private void enqueueOp(GattOp op) {
        if (mOpQueue.size() >= 36) {
            mOpQueue.pollFirst();
        }
        mOpQueue.addLast(op);
        drainQueueLocked();
    }

    private void clearOpQueue() {
        mHandler.removeCallbacks(mOpWatchdog);
        mHandler.removeCallbacks(mPostDiscoveryInitRunnable);
        mOpQueue.clear();
        mPendingContinuousPayload = null;
        mOpInFlight = false;
        mCurrentOp = null;
    }

    private void finishOp(boolean failed) {
        mHandler.removeCallbacks(mOpWatchdog);
        GattOp finished = mCurrentOp;
        mCurrentOp = null;
        mOpInFlight = false;
        if (failed && finished != null && finished.retriesLeft > 0
                && mGatt != null && mGattConnected) {
            GattOp retry = finished.withDecrementedRetry();
            Log.i(TAG, "Scheduling retry (" + retry.retriesLeft + " left) for GATT op "
                    + retry.label);
            mOpQueue.addFirst(retry);
            mHandler.postDelayed(this::drainQueueLocked, OP_RETRY_DELAY_MS);
            return;
        }
        drainQueueLocked();
    }

    private void drainQueueLocked() {
        if (mOpInFlight || mGatt == null || !mGattConnected) {
            return;
        }
        while (!mOpQueue.isEmpty() || mPendingContinuousPayload != null) {
            GattOp op;
            if (!mOpQueue.isEmpty()) {
                op = mOpQueue.pollFirst();
            } else {
                byte[] conPayload = mPendingContinuousPayload;
                mPendingContinuousPayload = null;
                if (conPayload == null || mHapticConChar == null) {
                    continue;
                }
                op = new GattOp(
                        OpType.WRITE_CHAR,
                        mHapticConChar,
                        conPayload,
                        "haptic-con",
                        0,
                        BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE);
            }
            if (op == null || op.characteristic == null) {
                continue;
            }
            int started = executeOp(op);
            if (started > 0) {
                mOpInFlight = true;
                mCurrentOp = op;
                mHandler.removeCallbacks(mOpWatchdog);
                mHandler.postDelayed(mOpWatchdog, OP_TIMEOUT_MS);
                return;
            }
            if (started < 0) {
                // Wedged mDeviceBusy recovery already triggered closeGatt().
                return;
            }
        }
    }

    /** Returns 1 if op started async, 0 if skipped cleanly, -1 if wedged recovery closed GATT. */
    private int executeOp(GattOp op) {
        try {
            switch (op.type) {
                case ENABLE_NOTIFY: {
                    mGatt.setCharacteristicNotification(op.characteristic, true);
                    BluetoothGattDescriptor cccd = op.characteristic.getDescriptor(UUID_CCCD);
                    if (cccd == null) {
                        Log.w(TAG, "Missing CCCD 0x2902 for " + op.label);
                        return 0;
                    }
                    int rc = mGatt.writeDescriptor(
                            cccd, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE);
                    if (rc != BluetoothStatusCodes.SUCCESS) {
                        // On Android 17 BluetoothGatt.writeDescriptor leaves mDeviceBusy=true on
                        // non-SUCCESS return; close & reconnect cleanly so the queue never wedges.
                        recoverWedgedGatt("writeDescriptor(" + op.label + ") rc=" + rc);
                        return -1;
                    }
                    return 1;
                }
                case READ_CHAR: {
                    boolean ok = mGatt.readCharacteristic(op.characteristic);
                    if (!ok) {
                        Log.w(TAG, "readCharacteristic(" + op.label + ") returned false");
                        return 0;
                    }
                    return 1;
                }
                case WRITE_CHAR: {
                    int writeType;
                    if (op.explicitWriteType >= 0) {
                        writeType = op.explicitWriteType;
                    } else if (UUID_HAPTIC_CON.equals(op.characteristic.getUuid())) {
                        writeType = BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE;
                    } else if (UUID_PEN_COMMON_CHAR.equals(op.characteristic.getUuid())) {
                        writeType = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT;
                    } else {
                        int props = op.characteristic.getProperties();
                        writeType = ((props & BluetoothGattCharacteristic.PROPERTY_WRITE) != 0)
                                ? BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
                                : BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE;
                    }
                    int rc = mGatt.writeCharacteristic(op.characteristic, op.payload, writeType);
                    if (rc != BluetoothStatusCodes.SUCCESS) {
                        Log.w(TAG, "writeCharacteristic(" + op.label + " ["
                                + bytesToHex(op.payload) + "]) rc=" + rc);
                        if (rc == BluetoothStatusCodes.ERROR_GATT_WRITE_REQUEST_BUSY) {
                            recoverWedgedGatt("writeCharacteristic busy on " + op.label);
                            return -1;
                        }
                        return 0;
                    }
                    return 1;
                }
                default:
                    return 0;
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "GATT op " + op.label + " threw", e);
            return 0;
        }
    }

    private void handleCommonNotification(byte[] value) {
        if (value.length < 2) {
            return;
        }
        int b0 = value[0] & 0xFF;
        int b1 = value[1] & 0xFF;
        // Stock motion-state notifications: CMD_PARKER_PEN_MOVE (0x010B) / STILL (0x000B)
        if ((b0 == 0x0B && b1 == 0x01) || (b0 == 0x01 && b1 == 0x0B)) {
            enqueueCommonCmd(CMD_ACK_MOVE, "ack-move");
            if (mListener != null) {
                mListener.onPenMotionChanged(true);
            }
        } else if ((b0 == 0x0B && b1 == 0x00) || (b0 == 0x00 && b1 == 0x0B)) {
            enqueueCommonCmd(CMD_ACK_STILL, "ack-still");
            if (mListener != null) {
                mListener.onPenMotionChanged(false);
            }
        }
    }

    private void updateLiveBattery(String penName, int pct) {
        if (pct <= 0 || pct > 100) {
            return;
        }
        boolean changed = (pct != mLiveBatteryPct);
        mLiveBatteryPct = pct;
        if (changed && mListener != null) {
            mListener.onBleBatteryLevelUpdated(penName, pct);
        }
    }

    public boolean isLenovoStylusDevice(BluetoothDevice device) {
        if (device == null) {
            return false;
        }
        String addr = device.getAddress();
        if (addr != null) {
            Set<String> known = mPrefs.getStringSet(PREF_KNOWN_PEN_MACS, null);
            if (known != null && known.contains(addr.toUpperCase(Locale.US))) {
                return true;
            }
        }
        String name = null;
        try {
            name = device.getName();
        } catch (RuntimeException ignored) {
            // No-op
        }
        if (name == null) {
            return false;
        }
        String lower = name.toLowerCase(Locale.US);
        return lower.contains("tab pen")
                || lower.contains("precision pen")
                || lower.contains("lenovo pen")
                || name.contains("\u8054\u60f3\u624b\u5199\u7b14");
    }

    private void rememberStylusMac(String address) {
        if (TextUtils.isEmpty(address) || ZERO_MAC.equals(address)) {
            return;
        }
        String norm = address.trim().toUpperCase(Locale.US);
        Set<String> existing = mPrefs.getStringSet(PREF_KNOWN_PEN_MACS, null);
        if (existing != null && existing.contains(norm)) {
            return;
        }
        Set<String> updated = new HashSet<>();
        if (existing != null) {
            updated.addAll(existing);
        }
        updated.add(norm);
        mPrefs.edit().putStringSet(PREF_KNOWN_PEN_MACS, updated).apply();
    }

    private static String shortUuid(UUID uuid) {
        if (uuid == null) {
            return "null";
        }
        String s = uuid.toString().toLowerCase(Locale.US);
        if (s.startsWith("0000") && s.length() >= 8) {
            return "0x" + s.substring(4, 8);
        }
        return s;
    }

    private static String bytesToHex(byte[] data) {
        if (data == null || data.length == 0) {
            return "";
        }
        StringBuilder sb = new StringBuilder(data.length * 3);
        for (int i = 0; i < data.length; i++) {
            if (i > 0) {
                sb.append(' ');
            }
            sb.append(String.format(Locale.US, "%02X", data[i] & 0xFF));
        }
        return sb.toString();
    }

    private static String resolvePenName(BluetoothDevice device) {
        try {
            String alias = device.getAlias();
            if (!TextUtils.isEmpty(alias)) {
                return alias;
            }
            String name = device.getName();
            if (!TextUtils.isEmpty(name)) {
                return name;
            }
        } catch (RuntimeException ignored) {
            // Fallback handled by caller
        }
        return null;
    }

    private static int safeGetBondState(BluetoothDevice device) {
        if (device == null) {
            return BluetoothDevice.BOND_NONE;
        }
        try {
            return device.getBondState();
        } catch (RuntimeException e) {
            return BluetoothDevice.BOND_NONE;
        }
    }

    private static int safeGetDeviceBatteryLevel(BluetoothDevice device) {
        try {
            int level = device.getBatteryLevel();
            return (level > 0 && level <= 100) ? level : -1;
        } catch (RuntimeException e) {
            return -1;
        }
    }

    private static boolean safeIsDeviceConnected(BluetoothDevice device) {
        try {
            return device.isConnected();
        } catch (RuntimeException e) {
            return false;
        }
    }
}
