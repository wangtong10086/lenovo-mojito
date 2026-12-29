// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;

import java.lang.reflect.Method;

/**
 * Lightweight, mainline-APEX-safe client wrapper for {@code "mojito_app_environment"}.
 *
 * <p>Uses cached reflection on {@code android.os.ServiceManager#getService(String)} so
 * modules compiled against {@code module_current} or {@code system_server_current}
 * (MediaProvider, Wifi, Bluetooth, Connectivity) and platform apps (Settings,
 * ContactsProvider, CalendarProvider) share one zero-duplication IPC entry point.
 *
 * <p>{@link #evaluate} and {@link #isEnabled} transact directly via raw {@link Parcel}
 * using a runtime-assembled interface descriptor so jarjar-repackaged APEXes
 * (such as {@code com.android.tethering} / {@code service-connectivity.jar}) cannot
 * rewrite the Binder interface token and are immune to R8 Stub/Proxy stripping.
 */
public final class MojitoPrivacyClient {
    public static final String SERVICE_NAME = "mojito_app_environment";

    public static final int ACTION_ALLOW = 0;
    public static final int ACTION_MOCK = 1;
    public static final int ACTION_DENY = 2;
    public static final int ACTION_ASK = 3;

    // Pinned to IMojitoAppEnvironmentManager.aidl explicit transaction IDs:
    //   isEnabled() = 1, evaluateAccess(...) = 16
    private static final int TX_IS_ENABLED = IBinder.FIRST_CALL_TRANSACTION + 1;
    private static final int TX_EVALUATE_ACCESS = IBinder.FIRST_CALL_TRANSACTION + 16;

    // Constructed dynamically so jarjar string-literal rewriting in APEXes (e.g.
    // service-connectivity.jar) never corrupts the wire interface token.
    private static final String INTERFACE_DESCRIPTOR = String.join(
            ".", "org", "mojito", "privacy", "IMojitoAppEnvironmentManager");

    private static volatile Method sGetServiceMethod;
    private static volatile boolean sReflectionFailed;
    private static volatile IBinder sCachedBinder;

    private MojitoPrivacyClient() {}

    public static IMojitoAppEnvironmentManager getService() {
        IBinder binder = getRawServiceBinder();
        if (binder == null) {
            return null;
        }
        return IMojitoAppEnvironmentManager.Stub.asInterface(binder);
    }

    public static boolean isEnabled() {
        IBinder binder = getRawServiceBinder();
        if (binder == null) {
            return false;
        }
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            data.writeInterfaceToken(INTERFACE_DESCRIPTOR);
            if (!binder.transact(TX_IS_ENABLED, data, reply, 0)) {
                return false;
            }
            reply.readException();
            return reply.readBoolean();
        } catch (RemoteException | SecurityException e) {
            if (!binder.isBinderAlive()) {
                clearCachedBinder(binder);
            }
            return false;
        } finally {
            reply.recycle();
            data.recycle();
        }
    }

    /**
     * Evaluates privacy policy for {@code callingUid}/{@code callingPackage} on a
     * {@code resourceName}/{@code operationName} access point.
     *
     * <p>Clears calling identity during the Binder hop so the service authenticates
     * the mediator process while evaluating the original app's UID/package.
     * Returns {@link #ACTION_ALLOW} only if the native service is unavailable during early boot.
     */
    public static int evaluate(
            int callingUid,
            String callingPackage,
            String resourceName,
            String operationName,
            String point) {
        if (callingUid < 0 || (callingUid % 100000) < 10000) {
            return ACTION_ALLOW;
        }
        IBinder binder = getRawServiceBinder();
        if (binder == null) {
            return ACTION_ALLOW;
        }
        final long token = Binder.clearCallingIdentity();
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            data.writeInterfaceToken(INTERFACE_DESCRIPTOR);
            data.writeInt(callingUid);
            data.writeString(callingPackage);
            data.writeString(resourceName);
            data.writeString(operationName);
            data.writeString(point);
            if (!binder.transact(TX_EVALUATE_ACCESS, data, reply, 0)) {
                return ACTION_DENY;
            }
            reply.readException();
            final int result = reply.readInt();
            return (result >= ACTION_ALLOW && result <= ACTION_ASK) ? result : ACTION_DENY;
        } catch (RemoteException | SecurityException e) {
            if (!binder.isBinderAlive()) {
                clearCachedBinder(binder);
            }
            return ACTION_DENY;
        } finally {
            reply.recycle();
            data.recycle();
            Binder.restoreCallingIdentity(token);
        }
    }

    private static void clearCachedBinder(IBinder stale) {
        synchronized (MojitoPrivacyClient.class) {
            if (sCachedBinder == stale) {
                sCachedBinder = null;
            }
        }
    }

    private static IBinder getRawServiceBinder() {
        IBinder cached = sCachedBinder;
        if (cached != null) {
            if (cached.isBinderAlive()) {
                return cached;
            }
            clearCachedBinder(cached);
        }
        if (sReflectionFailed) {
            return null;
        }
        synchronized (MojitoPrivacyClient.class) {
            cached = sCachedBinder;
            if (cached != null) {
                if (cached.isBinderAlive()) {
                    return cached;
                }
                sCachedBinder = null;
            }
            if (sReflectionFailed) {
                return null;
            }
            try {
                Method m = sGetServiceMethod;
                if (m == null) {
                    Class<?> sm = Class.forName("android.os.ServiceManager");
                    m = sm.getMethod("getService", String.class);
                    sGetServiceMethod = m;
                }
                IBinder resolved = (IBinder) m.invoke(null, SERVICE_NAME);
                if (resolved != null && resolved.isBinderAlive()) {
                    try {
                        final IBinder linked = resolved;
                        resolved.linkToDeath(() -> clearCachedBinder(linked), 0);
                    } catch (RemoteException e) {
                        return null;
                    }
                    sCachedBinder = resolved;
                }
                return resolved;
            } catch (ReflectiveOperationException e) {
                sReflectionFailed = true;
                return null;
            }
        }
    }
}
