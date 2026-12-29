// SPDX-License-Identifier: Apache-2.0
package com.android.server.mojito.privacy;

import android.accounts.Account;
import android.annotation.Nullable;
import android.content.ClipData;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.PackageManagerInternal;
import android.content.pm.Signature;
import android.content.pm.SigningInfo;
import android.location.Location;
import android.os.Binder;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Process;
import android.os.ResultReceiver;
import android.os.ShellCallback;
import android.os.SystemClock;
import android.os.SystemProperties;
import android.os.UserHandle;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Slog;

import com.android.internal.content.PackageMonitor;
import com.android.server.LocalServices;
import com.android.server.SystemService;

import org.mojito.privacy.AccessAudit;
import org.mojito.privacy.EnvironmentTemplates;
import org.mojito.privacy.Identity;
import org.mojito.privacy.Installation;
import org.mojito.privacy.MockEnvironment;
import org.mojito.privacy.Operation;
import org.mojito.privacy.Policy;
import org.mojito.privacy.PolicyStore;
import org.mojito.privacy.Resource;
import org.mojito.privacy.ResourceAccess;
import org.mojito.privacy.ResourceRule;

import java.io.FileDescriptor;
import java.io.IOException;
import java.io.PrintWriter;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.HexFormat;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Pure-native per-app privacy policy engine for
 * Lenovo Legion Y900 13 (TB522FU / mojito), Stage 3A (no custom kernel patches required).
 *
 * <p>Publishes Binder service {@code "mojito_app_environment"} and registers
 * {@link MojitoPrivacyInternal} via {@link LocalServices}.
 */
public final class MojitoPrivacyService extends SystemService {
    public static final String SERVICE_NAME = "mojito_app_environment";
    private static final String TAG = "MojitoPrivacyService";
    private static final String PROP_ENABLED = "ro.mojito.native_environment";
    private static final String PROP_BPF_LSM = "ro.mojito.privacy.bpf_lsm";

    private static final Path STORE_DIR = Path.of("/data/system/mojito_privacy");
    private static final Path POLICY_FILE = STORE_DIR.resolve("policy.bin");

    /**
     * Fixed platform-signed system role packages that are exempt from app-level
     * ASK/DENY/MOCK rules for internal OS operation (matches AGENTS.md OS-role contract).
     */
    private static final Set<String> FIXED_OS_ROLE_PACKAGES = Set.of(
            "android",
            "com.android.systemui",
            "com.android.settings",
            "com.android.providers.settings",
            "com.android.permissioncontroller",
            "com.google.android.permissioncontroller",
            "com.android.launcher3",
            "com.android.shell",
            "com.lenovo.settings",
            "com.android.photopicker",
            "com.google.android.photopicker"
    );

    /** Minimum system infrastructure packages always visible under PACKAGES filter. */
    private static final Set<String> ALWAYS_VISIBLE_PACKAGES = Set.of(
            "android",
            "com.android.systemui",
            "com.android.settings",
            "com.android.providers.settings",
            "com.android.permissioncontroller",
            "com.google.android.permissioncontroller",
            "com.android.webview",
            "com.google.android.webview"
    );

    /**
     * Explicit allowlist of privileged system provider / APEX packages permitted to invoke
     * {@code evaluateAccess()} on behalf of another calling UID (hardens #181 Note 2).
     */
    private static final Set<String> AUTHORIZED_MEDIATOR_PACKAGES = Set.of(
            "com.android.providers.contacts",
            "com.android.providers.calendar",
            "com.android.providers.media.module",
            "com.google.android.providers.media.module",
            "com.android.bluetooth",
            "com.google.android.bluetooth",
            "com.android.networkstack",
            "com.android.networkstack.tethering",
            "com.google.android.networkstack",
            "com.google.android.networkstack.tethering",
            "com.android.settings"
    );

    private static boolean isAuthorizedNativeMediatorAppId(int appId) {
        return appId == Process.ROOT_UID
                || appId == Process.SYSTEM_UID
                || appId == Process.SHELL_UID
                || appId == Process.BLUETOOTH_UID
                || appId == Process.MEDIA_UID
                || appId == Process.AUDIOSERVER_UID
                || appId == Process.CAMERASERVER_UID
                || appId == Process.NETWORK_STACK_UID;
    }

    private static final Set<ResourceAccess> STAGE3A_CAPABILITIES = Set.of(
            ResourceAccess.of(Resource.DEVICE_INFO, Operation.READ),
            ResourceAccess.of(Resource.DEBUG_SETTINGS, Operation.READ),
            ResourceAccess.of(Resource.PACKAGES, Operation.DISCOVER),
            ResourceAccess.of(Resource.CLIPBOARD, Operation.READ),
            ResourceAccess.of(Resource.CLIPBOARD, Operation.WRITE),
            ResourceAccess.of(Resource.CLIPBOARD, Operation.OBSERVE),
            ResourceAccess.of(Resource.LOCATION, Operation.READ),
            ResourceAccess.of(Resource.LOCATION, Operation.OBSERVE),
            ResourceAccess.of(Resource.ACCOUNTS, Operation.READ),
            ResourceAccess.of(Resource.WIFI_INFO, Operation.READ),
            ResourceAccess.of(Resource.BLUETOOTH_INFO, Operation.READ),
            ResourceAccess.of(Resource.NETWORK, Operation.CONNECT),
            ResourceAccess.of(Resource.CONTACTS, Operation.READ),
            ResourceAccess.of(Resource.CALENDAR, Operation.READ),
            ResourceAccess.of(Resource.MEDIA, Operation.READ),
            ResourceAccess.of(Resource.BLUETOOTH_INFO, Operation.DISCOVER),
            ResourceAccess.of(Resource.CAMERA, Operation.USE),
            ResourceAccess.of(Resource.MICROPHONE, Operation.USE)
    );

    private static final int MAX_IDENTITY_CACHE_ENTRIES = 2048;
    private static final int MAX_PENDING_AUDIT_KEYS = 4096;

    private record PackageCacheKey(int userId, String packageName) {
    }

    private record CachedPackageIdentity(
            boolean systemApp,
            boolean exemptOsRole,
            boolean authorizedMediatorPkg,
            Installation installation,
            List<Installation> singleInstallationList) {
    }

    private record CachedUidIdentity(
            boolean exemptOsRole,
            boolean authorizedMediator,
            List<Installation> installations) {
    }

    private static final class PendingAuditBucket {
        long count;
        long first;
        long last;
        boolean sealed;

        PendingAuditBucket(long now) {
            this.first = now;
            this.last = now;
        }
    }

    private final Context mContext;
    private final boolean mEnabled;
    private final PolicyStore mPolicyStore;
    private final AccessAudit mAudit = new AccessAudit();
    private final BinderService mBinderService = new BinderService();
    private final LocalService mLocalService = new LocalService();
    private final ConcurrentHashMap<PackageCacheKey, CachedPackageIdentity> mPackageIdentityCache =
            new ConcurrentHashMap<>();
    private final ConcurrentHashMap<Integer, CachedUidIdentity> mUidIdentityCache =
            new ConcurrentHashMap<>();
    private final AtomicLong mCacheGeneration = new AtomicLong(0);
    private final ConcurrentHashMap<AccessAudit.Key, PendingAuditBucket> mPendingAudit =
            new ConcurrentHashMap<>();
    private final AtomicBoolean mAuditDrainScheduled = new AtomicBoolean(false);
    private final Runnable mDrainAuditRunnable = () -> {
        mAuditDrainScheduled.set(false);
        drainPendingAudit();
    };
    private volatile HandlerThread mAuditThread;
    private volatile Handler mAuditHandler;
    private volatile boolean mPackageMonitorRegistered;
    private final PackageMonitor mPackageMonitor = new PackageMonitor(/* supportsPackageRestartQuery */ false) {
        @Override
        public void onPackageAdded(String packageName, int uid) {
            invalidatePackageAndUid(getChangingUserId(), packageName, uid);
        }

        @Override
        public void onPackageRemoved(String packageName, int uid) {
            invalidatePackageAndUid(getChangingUserId(), packageName, uid);
        }

        @Override
        public void onPackageRemovedAllUsers(String packageName, int uid) {
            clearIdentityCaches();
        }

        @Override
        public void onPackageUpdateStarted(String packageName, int uid) {
            invalidatePackageAndUid(getChangingUserId(), packageName, uid);
        }

        @Override
        public void onPackageUpdateFinished(String packageName, int uid) {
            invalidatePackageAndUid(getChangingUserId(), packageName, uid);
        }

        @Override
        public boolean onPackageChanged(String packageName, int uid, String[] components) {
            invalidatePackageAndUid(getChangingUserId(), packageName, uid);
            return false;
        }

        @Override
        public void onPackageModified(String packageName) {
            invalidatePackageAndUid(getChangingUserId(), packageName, -1);
        }

        @Override
        public void onPackageDisappeared(String packageName, int reason) {
            invalidatePackageAndUid(getChangingUserId(), packageName, -1);
        }

        @Override
        public void onPackageAppeared(String packageName, int reason) {
            invalidatePackageAndUid(getChangingUserId(), packageName, -1);
        }

        @Override
        public void onUidRemoved(int uid) {
            mCacheGeneration.incrementAndGet();
            mUidIdentityCache.remove(uid);
        }
    };

    public MojitoPrivacyService(Context context) {
        super(context);
        mContext = context;
        mEnabled = SystemProperties.getBoolean(PROP_ENABLED, false);
        mPolicyStore = new PolicyStore(new AtomicFileStorage(POLICY_FILE), STAGE3A_CAPABILITIES);
    }

    @Override
    public void onStart() {
        HandlerThread auditThread = new HandlerThread(
                "MojitoPrivacyAudit", Process.THREAD_PRIORITY_BACKGROUND);
        auditThread.start();
        mAuditThread = auditThread;
        mAuditHandler = new Handler(auditThread.getLooper());
        publishBinderService(SERVICE_NAME, mBinderService);
        publishLocalService(MojitoPrivacyInternal.class, mLocalService);
        Slog.i(TAG, "Started " + SERVICE_NAME
                + " (enabled=" + mEnabled
                + ", bpf_lsm=" + SystemProperties.getInt(PROP_BPF_LSM, 0)
                + ", healthy=" + mPolicyStore.healthy()
                + ", entries=" + mPolicyStore.entries().size() + ")");
    }

    @Override
    public void onBootPhase(int phase) {
        if (phase == PHASE_SYSTEM_SERVICES_READY && !mPackageMonitorRegistered) {
            Handler handler = mAuditHandler;
            if (handler != null) {
                try {
                    mPackageMonitor.register(mContext, UserHandle.ALL, handler);
                    mPackageMonitorRegistered = true;
                    // Flush any early-boot entries resolved before package callbacks were active.
                    clearIdentityCaches();
                } catch (RuntimeException e) {
                    Slog.w(TAG, "Failed registering PackageMonitor for identity cache invalidation", e);
                }
            }
        } else if (phase == PHASE_BOOT_COMPLETED) {
            Slog.i(TAG, "Boot completed; " + SERVICE_NAME + " active (enabled=" + mEnabled + ")");
        }
    }

    @Override
    public void onUserStopped(TargetUser user) {
        if (user != null) {
            invalidateUser(user.getUserIdentifier());
        }
    }

    private boolean isManagementCaller() {
        int appId = UserHandle.getAppId(Binder.getCallingUid());
        if (appId == Process.ROOT_UID || appId == Process.SYSTEM_UID || appId == Process.SHELL_UID) {
            return true;
        }
        return mContext.checkCallingPermission(android.Manifest.permission.MANAGE_USERS)
                == PackageManager.PERMISSION_GRANTED;
    }

    private int resolveEffectiveUid(int callingUid) {
        if (Process.isSdkSandboxUid(callingUid)) {
            return Process.getAppUidForSdkSandboxUid(callingUid);
        }
        if (Process.isIsolatedUid(callingUid)) {
            PackageManagerInternal pmi = LocalServices.getService(PackageManagerInternal.class);
            if (pmi != null) {
                int ownerUid = pmi.getIsolatedOwnerUid(callingUid);
                if (ownerUid >= 0) {
                    return ownerUid;
                }
            }
        }
        return callingUid;
    }

    private void enforceManagementCaller() {
        if (!isManagementCaller()) {
            throw new SecurityException(
                    "Caller UID " + Binder.getCallingUid()
                            + " is not authorized to manage mojito_app_environment");
        }
    }

    private void clearIdentityCaches() {
        mCacheGeneration.incrementAndGet();
        mUidIdentityCache.clear();
        mPackageIdentityCache.clear();
    }

    private void invalidatePackageAndUid(int userId, @Nullable String packageName, int uid) {
        mCacheGeneration.incrementAndGet();
        if (uid >= 0) {
            mUidIdentityCache.remove(uid);
        }
        if (packageName == null || packageName.isEmpty()) {
            if (uid < 0) {
                clearIdentityCaches();
            }
            return;
        }
        if (userId >= 0) {
            mPackageIdentityCache.remove(new PackageCacheKey(userId, packageName));
        } else {
            mPackageIdentityCache.keySet().removeIf(k -> packageName.equals(k.packageName()));
        }
        // Evict shared-UID entries referencing this package (or when uid is not supplied).
        mUidIdentityCache.entrySet().removeIf(entry -> {
            for (Installation inst : entry.getValue().installations()) {
                if (packageName.equals(inst.identity().packageName())
                        && (userId < 0 || inst.identity().userId() == userId)) {
                    return true;
                }
            }
            return false;
        });
    }

    private void invalidateUser(int userId) {
        mCacheGeneration.incrementAndGet();
        mPackageIdentityCache.keySet().removeIf(k -> k.userId() == userId);
        mUidIdentityCache.keySet().removeIf(uid -> UserHandle.getUserId(uid) == userId);
    }

    private void recordAuditAsync(AccessAudit.Key key, long now) {
        if (mPendingAudit.size() >= MAX_PENDING_AUDIT_KEYS) {
            scheduleAuditDrain();
            if (mPendingAudit.size() >= MAX_PENDING_AUDIT_KEYS * 2) {
                drainPendingAudit();
            }
        }
        for (;;) {
            PendingAuditBucket bucket = mPendingAudit.get(key);
            if (bucket == null) {
                PendingAuditBucket fresh = new PendingAuditBucket(now);
                PendingAuditBucket existing = mPendingAudit.putIfAbsent(key, fresh);
                bucket = existing != null ? existing : fresh;
            }
            synchronized (bucket) {
                if (!bucket.sealed) {
                    bucket.count++;
                    if (now < bucket.first) bucket.first = now;
                    if (now > bucket.last) bucket.last = now;
                    break;
                }
            }
            mPendingAudit.remove(key, bucket);
        }
        scheduleAuditDrain();
    }

    private void scheduleAuditDrain() {
        Handler handler = mAuditHandler;
        if (handler == null) {
            drainPendingAudit();
            return;
        }
        if (mAuditDrainScheduled.compareAndSet(false, true)) {
            if (!handler.post(mDrainAuditRunnable)) {
                mAuditDrainScheduled.set(false);
                drainPendingAudit();
            }
        }
    }

    private void drainPendingAudit() {
        if (mPendingAudit.isEmpty()) {
            return;
        }
        for (var it = mPendingAudit.entrySet().iterator(); it.hasNext(); ) {
            var entry = it.next();
            AccessAudit.Key key = entry.getKey();
            PendingAuditBucket bucket = entry.getValue();
            final long count;
            final long first;
            final long last;
            synchronized (bucket) {
                if (bucket.sealed) {
                    mPendingAudit.remove(key, bucket);
                    continue;
                }
                bucket.sealed = true;
                count = bucket.count;
                first = bucket.first;
                last = bucket.last;
            }
            mPendingAudit.remove(key, bucket);
            if (count > 0) {
                mAudit.recordBatch(key, first, last, count);
            }
        }
    }

    @Nullable
    private CachedPackageIdentity resolvePackageIdentity(int userId, String packageName) {
        if (packageName == null || packageName.isEmpty()) {
            return null;
        }
        PackageCacheKey key = new PackageCacheKey(userId, packageName);
        CachedPackageIdentity cached = mPackageIdentityCache.get(key);
        if (cached != null) {
            return cached;
        }
        final long gen = mCacheGeneration.get();
        final long token = Binder.clearCallingIdentity();
        try {
            PackageManager pm = mContext.getPackageManager();
            if (pm == null) {
                return null;
            }
            PackageInfo pi;
            try {
                pi = pm.getPackageInfoAsUser(packageName, PackageManager.GET_SIGNING_CERTIFICATES, userId);
            } catch (PackageManager.NameNotFoundException e) {
                return null;
            }
            if (pi == null) {
                return null;
            }
            boolean systemApp = pi.applicationInfo != null
                    && (pi.applicationInfo.isSystemApp() || pi.applicationInfo.isUpdatedSystemApp());
            boolean exemptOsRole = systemApp && FIXED_OS_ROLE_PACKAGES.contains(packageName);
            boolean authorizedMediatorPkg = systemApp && AUTHORIZED_MEDIATOR_PACKAGES.contains(packageName);
            String digest = signingDigestHex(pi);
            String instance = installationInstanceUuid(userId, packageName, pi.firstInstallTime, digest);
            Installation inst = new Installation(new Identity(userId, packageName, digest), instance);
            CachedPackageIdentity resolved = new CachedPackageIdentity(
                    systemApp, exemptOsRole, authorizedMediatorPkg, inst, List.of(inst));
            if (mCacheGeneration.get() == gen) {
                if (mPackageIdentityCache.size() >= MAX_IDENTITY_CACHE_ENTRIES) {
                    mPackageIdentityCache.clear();
                }
                mPackageIdentityCache.put(key, resolved);
            }
            return resolved;
        } finally {
            Binder.restoreCallingIdentity(token);
        }
    }

    @Nullable
    private CachedUidIdentity resolveUidIdentity(int effectiveUid) {
        if (effectiveUid < 0 || UserHandle.getAppId(effectiveUid) < Process.FIRST_APPLICATION_UID) {
            return null;
        }
        CachedUidIdentity cached = mUidIdentityCache.get(effectiveUid);
        if (cached != null) {
            return cached;
        }
        final long gen = mCacheGeneration.get();
        final long token = Binder.clearCallingIdentity();
        try {
            PackageManager pm = mContext.getPackageManager();
            if (pm == null) {
                return null;
            }
            String[] pkgs = pm.getPackagesForUid(effectiveUid);
            if (pkgs == null || pkgs.length == 0) {
                return null;
            }
            int userId = UserHandle.getUserId(effectiveUid);
            boolean allExempt = true;
            boolean allSystem = true;
            boolean anyAuthorizedMediator = false;
            List<Installation> out = new ArrayList<>(pkgs.length);
            for (String pkg : pkgs) {
                if (pkg == null || pkg.isEmpty()) {
                    allExempt = false;
                    allSystem = false;
                    continue;
                }
                CachedPackageIdentity pkgId = resolvePackageIdentity(userId, pkg);
                if (pkgId == null) {
                    allExempt = false;
                    allSystem = false;
                    continue;
                }
                if (!pkgId.exemptOsRole()) {
                    allExempt = false;
                }
                if (!pkgId.systemApp()) {
                    allSystem = false;
                }
                if (pkgId.authorizedMediatorPkg()) {
                    anyAuthorizedMediator = true;
                }
                out.add(pkgId.installation());
            }
            if (out.isEmpty()) {
                return null;
            }
            List<Installation> immutable = (out.size() == 1) ? List.of(out.get(0)) : List.copyOf(out);
            CachedUidIdentity resolved = new CachedUidIdentity(
                    allExempt, allSystem && anyAuthorizedMediator, immutable);
            if (mCacheGeneration.get() == gen) {
                if (mUidIdentityCache.size() >= MAX_IDENTITY_CACHE_ENTRIES) {
                    mUidIdentityCache.clear();
                }
                mUidIdentityCache.put(effectiveUid, resolved);
            }
            return resolved;
        } finally {
            Binder.restoreCallingIdentity(token);
        }
    }

    private boolean isExemptOsRoleInternal(int callingUid, @Nullable String callingPackage) {
        int appId = UserHandle.getAppId(callingUid);
        if (appId < Process.FIRST_APPLICATION_UID) {
            return true;
        }
        int userId = UserHandle.getUserId(callingUid);
        if (callingPackage != null && !callingPackage.isEmpty()) {
            if (!FIXED_OS_ROLE_PACKAGES.contains(callingPackage)) {
                return false;
            }
            CachedPackageIdentity pkgId = resolvePackageIdentity(userId, callingPackage);
            return pkgId != null && pkgId.exemptOsRole();
        }
        CachedUidIdentity uidId = resolveUidIdentity(callingUid);
        return uidId != null && uidId.exemptOsRole();
    }

    @Nullable
    private List<Installation> resolveInstallations(int userId, @Nullable String packageName, int callingUid) {
        if (packageName != null && !packageName.isEmpty()) {
            CachedPackageIdentity pkgId = resolvePackageIdentity(userId, packageName);
            return pkgId != null ? pkgId.singleInstallationList() : null;
        }
        if (callingUid >= 0 && UserHandle.getAppId(callingUid) >= Process.FIRST_APPLICATION_UID) {
            if (userId == UserHandle.getUserId(callingUid)) {
                CachedUidIdentity uidId = resolveUidIdentity(callingUid);
                return uidId != null ? uidId.installations() : null;
            }
            final long token = Binder.clearCallingIdentity();
            try {
                PackageManager pm = mContext.getPackageManager();
                if (pm == null) {
                    return null;
                }
                String[] pkgs = pm.getPackagesForUid(callingUid);
                if (pkgs == null || pkgs.length == 0) {
                    return null;
                }
                List<Installation> out = new ArrayList<>(pkgs.length);
                for (String pkg : pkgs) {
                    CachedPackageIdentity pkgId = resolvePackageIdentity(userId, pkg);
                    if (pkgId != null) {
                        out.add(pkgId.installation());
                    }
                }
                return out.isEmpty() ? null : List.copyOf(out);
            } finally {
                Binder.restoreCallingIdentity(token);
            }
        }
        return null;
    }

    private static String signingDigestHex(PackageInfo pi) {
        byte[] certBytes = null;
        SigningInfo si = pi.signingInfo;
        if (si != null) {
            Signature[] sigs = si.getApkContentsSigners();
            if (sigs != null && sigs.length > 0 && sigs[0] != null) {
                certBytes = sigs[0].toByteArray();
            }
        }
        if (certBytes == null) {
            certBytes = ("unsigned:" + pi.packageName).getBytes(StandardCharsets.UTF_8);
        }
        return HexFormat.of().formatHex(sha256(certBytes));
    }

    private static String installationInstanceUuid(
            int userId, String packageName, long firstInstallTime, String digest) {
        byte[] seed = (userId + ":" + packageName + ":" + firstInstallTime + ":" + digest)
                .getBytes(StandardCharsets.UTF_8);
        return UUID.nameUUIDFromBytes(seed).toString();
    }

    private static byte[] installationBytes(Installation inst) {
        byte[] hash = sha256((inst.identity().userId() + ":" + inst.identity().packageName()
                + ":" + inst.instance()).getBytes(StandardCharsets.UTF_8));
        byte[] sixteen = new byte[16];
        System.arraycopy(hash, 0, sixteen, 0, 16);
        return sixteen;
    }

    private static byte[] sha256(byte[] input) {
        try {
            return MessageDigest.getInstance("SHA-256").digest(input);
        } catch (NoSuchAlgorithmException impossible) {
            throw new AssertionError(impossible);
        }
    }

    private record EvaluationResult(
            ResourceRule.Action action,
            Policy policy,
            @Nullable Installation primaryInstallation) {
    }

    private EvaluationResult evaluateInternal(
            int callingUid,
            @Nullable String callingPackage,
            Resource resource,
            Operation operation,
            String point) {
        if (!mEnabled) {
            return new EvaluationResult(ResourceRule.Action.ALLOW, Policy.SYSTEM, null);
        }
        final int effectiveUid = resolveEffectiveUid(callingUid);
        if (UserHandle.getAppId(effectiveUid) < Process.FIRST_APPLICATION_UID) {
            return new EvaluationResult(ResourceRule.Action.ALLOW, Policy.SYSTEM, null);
        }
        final int userId = UserHandle.getUserId(effectiveUid);
        final List<Installation> installations;
        if (callingPackage != null && !callingPackage.isEmpty()) {
            CachedPackageIdentity pkgId = resolvePackageIdentity(userId, callingPackage);
            if (pkgId != null && pkgId.exemptOsRole()) {
                return new EvaluationResult(ResourceRule.Action.ALLOW, Policy.SYSTEM, null);
            }
            installations = (pkgId != null) ? pkgId.singleInstallationList() : null;
        } else {
            CachedUidIdentity uidId = resolveUidIdentity(effectiveUid);
            if (uidId != null && uidId.exemptOsRole()) {
                return new EvaluationResult(ResourceRule.Action.ALLOW, Policy.SYSTEM, null);
            }
            installations = (uidId != null) ? uidId.installations() : null;
        }
        if (installations == null || installations.isEmpty()) {
            // Fail closed when caller attribution cannot be resolved (AGENTS.md contract).
            recordAuditAsync(new AccessAudit.Key(
                    callingUid,
                    callingPackage == null ? ("uid:" + callingUid) : callingPackage,
                    resource, operation.name(), mPolicyStore.version(),
                    ResourceRule.Action.DENY, point + ":unresolved"),
                    System.currentTimeMillis());
            return new EvaluationResult(ResourceRule.Action.DENY, Policy.LOCKDOWN, null);
        }
        PolicyStore.Snapshot snap = mPolicyStore.snapshot(installations, true);
        if (!snap.healthy()) {
            recordAuditAsync(new AccessAudit.Key(
                    callingUid, installations.get(0).identity().packageName(),
                    resource, operation.name(), snap.version(),
                    ResourceRule.Action.DENY, point + ":unhealthy"),
                    System.currentTimeMillis());
            return new EvaluationResult(ResourceRule.Action.DENY, Policy.LOCKDOWN, installations.get(0));
        }
        ResourceRule rule = snap.policy().rule(resource, operation);
        ResourceRule.Action action = rule.action();
        recordAuditAsync(new AccessAudit.Key(
                callingUid, installations.get(0).identity().packageName(),
                resource, operation.name(), snap.version(), action, point),
                System.currentTimeMillis());
        return new EvaluationResult(action, snap.policy(), installations.get(0));
    }

    private String syntheticAndroidId(Policy policy, @Nullable Installation inst) {
        if (inst == null) {
            return "0000000000000000";
        }
        MockEnvironment env = MockEnvironment.from(policy, installationBytes(inst));
        byte[] h = sha256(("mojito:ssaid:" + env.revision()).getBytes(StandardCharsets.UTF_8));
        return HexFormat.of().formatHex(h, 0, 8);
    }

    private Location syntheticLocation(String provider, Policy policy, @Nullable Installation inst) {
        Location loc = new Location(provider == null ? "fused" : provider);
        if (inst != null) {
            MockEnvironment env = MockEnvironment.from(policy, installationBytes(inst));
            loc.setLatitude(env.latitude());
            loc.setLongitude(env.longitude());
            loc.setAltitude(env.altitudeMeters());
            loc.setAccuracy(env.accuracyMeters());
        } else {
            loc.setLatitude(0.0);
            loc.setLongitude(0.0);
            loc.setAccuracy(25.0f);
        }
        loc.setTime(System.currentTimeMillis());
        loc.setElapsedRealtimeNanos(SystemClock.elapsedRealtimeNanos());
        return loc;
    }

    // ---- Internal management methods shared by Binder RPC & ShellCommand ----

    String getStatusJsonInternal() {
        drainPendingAudit();
        return "{"
                + "\"service\":\"" + SERVICE_NAME + "\","
                + "\"enabled\":" + mEnabled + ","
                + "\"bpf_lsm\":" + SystemProperties.getInt(PROP_BPF_LSM, 0) + ","
                + "\"policy_healthy\":" + mPolicyStore.healthy() + ","
                + "\"policy_version\":" + mPolicyStore.version() + ","
                + "\"tracked_installations\":" + mPolicyStore.entries().size() + ","
                + "\"audit_events\":" + mAudit.eventCount() + ","
                + "\"resource_count\":" + Resource.ALL.length
                + "}";
    }

    String[] listResourcesInternal() {
        String[] out = new String[Resource.ALL.length];
        for (int i = 0; i < Resource.ALL.length; i++) {
            out[i] = Resource.ALL[i].name();
        }
        return out;
    }

    String[] listManagedPackagesInternal(int userId) {
        final long token = Binder.clearCallingIdentity();
        try {
            PackageManager pm = mContext.getPackageManager();
            if (pm == null) {
                return new String[0];
            }
            List<ApplicationInfo> installed = pm.getInstalledApplicationsAsUser(0, userId);
            List<String> out = new ArrayList<>();
            for (ApplicationInfo ai : installed) {
                if (ai == null || ai.packageName == null) continue;
                if (FIXED_OS_ROLE_PACKAGES.contains(ai.packageName)) continue;
                boolean thirdParty = !ai.isSystemApp() || ai.isUpdatedSystemApp();
                if (thirdParty || hasLauncherActivityForUser(pm, ai.packageName, userId)) {
                    out.add(ai.packageName);
                }
            }
            out.sort(String::compareTo);
            return out.toArray(new String[0]);
        } finally {
            Binder.restoreCallingIdentity(token);
        }
    }

    private static boolean hasLauncherActivityForUser(
            PackageManager pm, String packageName, int userId) {
        Intent launchIntent = new Intent(Intent.ACTION_MAIN)
                .addCategory(Intent.CATEGORY_LAUNCHER)
                .setPackage(packageName);
        return !pm.queryIntentActivitiesAsUser(launchIntent, 0, userId).isEmpty();
    }

    String[] listTemplatesInternal() {
        List<EnvironmentTemplates.AppTemplate> builtins = EnvironmentTemplates.builtinAppTemplates();
        String[] out = new String[builtins.size()];
        for (int i = 0; i < builtins.size(); i++) {
            out[i] = builtins.get(i).id();
        }
        return out;
    }

    String getPackagePolicyJsonInternal(int userId, String packageName) {
        List<Installation> installs = resolveInstallations(userId, packageName, -1);
        if (installs == null || installs.isEmpty()) {
            throw new IllegalArgumentException("Package not found for user " + userId + ": " + packageName);
        }
        PolicyStore.Snapshot snap = mPolicyStore.snapshot(installs, true);
        StringBuilder sb = new StringBuilder();
        sb.append("{\"user\":").append(userId)
                .append(",\"package\":\"").append(escape(packageName)).append("\"")
                .append(",\"version\":").append(snap.version())
                .append(",\"healthy\":").append(snap.healthy())
                .append(",\"rules\":{");
        boolean first = true;
        for (Map.Entry<ResourceAccess, ResourceRule> e : snap.policy().operationRules().entrySet()) {
            if (!first) sb.append(',');
            first = false;
            sb.append('"')
                    .append(e.getKey().resource().name()).append('/').append(e.getKey().operation().name())
                    .append("\":\"")
                    .append(e.getValue().action().name()).append(':')
                    .append(e.getValue().lifetime().name())
                    .append('"');
        }
        sb.append("}}");
        return sb.toString();
    }

    boolean setRuleInternal(
            int userId, String packageName, String resourceName,
            String operationName, String actionName, String lifetimeName) {
        List<Installation> installs = resolveInstallations(userId, packageName, -1);
        if (installs == null || installs.isEmpty()) {
            throw new IllegalArgumentException("Package not found: " + packageName);
        }
        Resource resource = Resource.valueOf(resourceName.trim().toUpperCase(Locale.ROOT));
        Operation op = Operation.valueOf(operationName.trim().toUpperCase(Locale.ROOT));
        ResourceRule.Action action = ResourceRule.Action.valueOf(actionName.trim().toUpperCase(Locale.ROOT));
        ResourceRule.Lifetime lifetime = ResourceRule.Lifetime.valueOf(lifetimeName.trim().toUpperCase(Locale.ROOT));
        ResourceRule rule = new ResourceRule(action, lifetime, Set.of(), Map.of());
        synchronized (mPolicyStore) {
            PolicyStore.Snapshot snap = mPolicyStore.snapshot(installs, true);
            Policy updated = snap.policy().with(resource, op, rule);
            try {
                mPolicyStore.update(installs, updated, snap.version());
                clearIdentityCaches();
                return true;
            } catch (IOException e) {
                Slog.e(TAG, "Failed persisting rule for " + packageName, e);
                return false;
            }
        }
    }

    boolean applyTemplateInternal(int userId, String packageName, String templateId, String applyModeRaw) {
        List<Installation> installs = resolveInstallations(userId, packageName, -1);
        if (installs == null || installs.isEmpty()) {
            throw new IllegalArgumentException("Package not found: " + packageName);
        }
        EnvironmentTemplates.AppTemplate template = EnvironmentTemplates.builtinAppTemplate(templateId);
        if (template == null) {
            throw new IllegalArgumentException("Unknown template: " + templateId);
        }
        EnvironmentTemplates.ApplyMode mode = EnvironmentTemplates.ApplyMode.parse(applyModeRaw);
        synchronized (mPolicyStore) {
            PolicyStore.Snapshot snap = mPolicyStore.snapshot(installs, true);
            Policy next = (mode == EnvironmentTemplates.ApplyMode.REPLACE)
                    ? Policy.DEFAULT
                    : snap.policy();
            for (Map.Entry<ResourceAccess, EnvironmentTemplates.TemplateRule> entry
                    : template.rules().entrySet()) {
                EnvironmentTemplates.TemplateRule tr = entry.getValue();
                ResourceRule rr = new ResourceRule(tr.action(), tr.lifetime(), tr.scope(), tr.mock());
                next = next.with(entry.getKey(), rr);
            }
            if (!template.mockScene().isEmpty()) {
                next = next.withScene(template.mockScene());
            }
            try {
                mPolicyStore.update(installs, next, snap.version());
                clearIdentityCaches();
                return true;
            } catch (IOException e) {
                Slog.e(TAG, "Failed applying template " + templateId + " to " + packageName, e);
                return false;
            }
        }
    }

    boolean resetPackageInternal(int userId, String packageName) {
        List<Installation> installs = resolveInstallations(userId, packageName, -1);
        if (installs == null || installs.isEmpty()) {
            throw new IllegalArgumentException("Package not found: " + packageName);
        }
        synchronized (mPolicyStore) {
            PolicyStore.Snapshot snap = mPolicyStore.snapshot(installs, true);
            try {
                mPolicyStore.update(installs, Policy.DEFAULT, snap.version());
                clearIdentityCaches();
                return true;
            } catch (IOException e) {
                Slog.e(TAG, "Failed resetting policy for " + packageName, e);
                return false;
            }
        }
    }

    String getAuditLogJsonInternal(int maxEntries) {
        int limit = Math.max(1, Math.min(maxEntries, 500));
        drainPendingAudit();
        long now = System.currentTimeMillis();
        mAudit.flushPendingAllow(now);
        List<AccessAudit.Event> events = mAudit.snapshot(now);
        int start = Math.max(0, events.size() - limit);
        StringBuilder sb = new StringBuilder("[");
        boolean first = true;
        for (int i = start; i < events.size(); i++) {
            AccessAudit.Event ev = events.get(i);
            if (!first) sb.append(',');
            first = false;
            sb.append("{\"uid\":").append(ev.key().uid())
                    .append(",\"subject\":\"").append(escape(ev.key().subject())).append("\"")
                    .append(",\"resource\":\"").append(ev.key().resource().name()).append("\"")
                    .append(",\"operation\":\"").append(escape(ev.key().operation())).append("\"")
                    .append(",\"result\":\"").append(ev.key().result().name()).append("\"")
                    .append(",\"point\":\"").append(escape(ev.key().point())).append("\"")
                    .append(",\"count\":").append(ev.count())
                    .append(",\"last\":").append(ev.last())
                    .append('}');
        }
        sb.append(']');
        return sb.toString();
    }

    private static String escape(String raw) {
        if (raw == null) return "";
        return raw.replace("\\", "\\\\").replace("\"", "\\\"");
    }

    // ---- LocalServices implementation ----

    private final class LocalService extends MojitoPrivacyInternal {
        @Override
        public boolean isEnabled() {
            return mEnabled;
        }

        @Override
        public boolean isExemptOsRole(int callingUid, @Nullable String callingPackage) {
            return isExemptOsRoleInternal(callingUid, callingPackage);
        }

        @Override
        public ResourceRule.Action evaluate(
                int callingUid,
                @Nullable String callingPackage,
                Resource resource,
                Operation operation,
                String point) {
            return evaluateInternal(callingUid, callingPackage, resource, operation, point).action();
        }

        @Override
        @Nullable
        public ClipData filterPrimaryClip(
                int callingUid, @Nullable String callingPackage, @Nullable ClipData realClip) {
            EvaluationResult res = evaluateInternal(
                    callingUid, callingPackage, Resource.CLIPBOARD, Operation.READ, "clipboard.getPrimaryClip");
            switch (res.action()) {
                case DENY:
                    return null;
                case MOCK: {
                    ResourceRule rule = res.policy().rule(Resource.CLIPBOARD, Operation.READ);
                    String text = rule.mock().getOrDefault("text", "");
                    return ClipData.newPlainText("mojito_mock", text);
                }
                case ALLOW:
                case ASK:
                default:
                    return realClip;
            }
        }

        @Override
        @Nullable
        public Location filterLastLocation(
                int callingUid, @Nullable String callingPackage, String provider,
                @Nullable Location realLocation) {
            EvaluationResult res = evaluateInternal(
                    callingUid, callingPackage, Resource.LOCATION, Operation.READ, "location.getLastLocation");
            switch (res.action()) {
                case DENY:
                    return null;
                case MOCK:
                    return syntheticLocation(provider, res.policy(), res.primaryInstallation());
                case ALLOW:
                case ASK:
                default:
                    return realLocation;
            }
        }

        @Override
        public Account[] filterAccounts(
                int callingUid, @Nullable String callingPackage, @Nullable Account[] realAccounts) {
            EvaluationResult res = evaluateInternal(
                    callingUid, callingPackage, Resource.ACCOUNTS, Operation.READ, "accounts.getAccounts");
            switch (res.action()) {
                case DENY:
                    return new Account[0];
                case MOCK:
                    return new Account[]{new Account("user@mojito.invalid", "org.mojito.synthetic")};
                case ALLOW:
                case ASK:
                default:
                    return realAccounts == null ? new Account[0] : realAccounts;
            }
        }

        @Override
        public boolean shouldFilterPackage(int callingUid, int userId, String targetPackage) {
            if (!mEnabled || targetPackage == null || ALWAYS_VISIBLE_PACKAGES.contains(targetPackage)) {
                return false;
            }
            final int effectiveUid = resolveEffectiveUid(callingUid);
            if (UserHandle.getAppId(effectiveUid) < Process.FIRST_APPLICATION_UID) {
                return false;
            }
            CachedUidIdentity uidId = resolveUidIdentity(effectiveUid);
            if (uidId == null) {
                recordAuditAsync(new AccessAudit.Key(
                        callingUid, "uid:" + callingUid,
                        Resource.PACKAGES, Operation.DISCOVER.name(), mPolicyStore.version(),
                        ResourceRule.Action.DENY, "pm.shouldFilterApplication:unresolved"),
                        System.currentTimeMillis());
                return true;
            }
            if (uidId.exemptOsRole()) {
                return false;
            }
            PolicyStore.Snapshot snap = mPolicyStore.snapshot(uidId.installations(), true);
            if (!snap.healthy()) {
                recordAuditAsync(new AccessAudit.Key(
                        callingUid, uidId.installations().get(0).identity().packageName(),
                        Resource.PACKAGES, Operation.DISCOVER.name(), snap.version(),
                        ResourceRule.Action.DENY, "pm.shouldFilterApplication:unhealthy"),
                        System.currentTimeMillis());
                return true;
            }
            Policy policy = snap.policy();
            ResourceRule.Action action = policy.rule(Resource.PACKAGES, Operation.DISCOVER).action();
            // Zero-overhead fast path: default ASK on PACKAGES/DISCOVER is non-filtering
            // (ComputerEngine checks ~250 target packages per getInstalledPackages() call).
            // Explicit ALLOW, DENY, and MOCK rules are always audited asynchronously.
            if (action == ResourceRule.Action.ASK) {
                return false;
            }
            recordAuditAsync(new AccessAudit.Key(
                    callingUid, uidId.installations().get(0).identity().packageName(),
                    Resource.PACKAGES, Operation.DISCOVER.name(), snap.version(),
                    action, "pm.shouldFilterApplication"),
                    System.currentTimeMillis());
            if (action == ResourceRule.Action.ALLOW) {
                return false;
            }
            return !policy.visiblePackages().contains(targetPackage);
        }
    }

    // ---- Binder service implementation ----

    private final class BinderService extends org.mojito.privacy.IMojitoAppEnvironmentManager.Stub {
        @Override
        public boolean isEnabled() {
            return mEnabled;
        }

        @Override
        public String getStatusJson() {
            enforceManagementCaller();
            return getStatusJsonInternal();
        }

        @Override
        public String[] listResources() {
            return listResourcesInternal();
        }

        @Override
        public String getPackagePolicyJson(int userId, String packageName) {
            enforceManagementCaller();
            return getPackagePolicyJsonInternal(userId, packageName);
        }

        @Override
        public boolean setRule(int userId, String packageName, String resourceName,
                String operationName, String actionName, String lifetimeName) {
            enforceManagementCaller();
            return setRuleInternal(userId, packageName, resourceName, operationName, actionName, lifetimeName);
        }

        @Override
        public boolean applyTemplate(int userId, String packageName, String templateId, String applyMode) {
            enforceManagementCaller();
            return applyTemplateInternal(userId, packageName, templateId, applyMode);
        }

        @Override
        public boolean resetPackage(int userId, String packageName) {
            enforceManagementCaller();
            return resetPackageInternal(userId, packageName);
        }

        @Override
        public String[] listTemplates() {
            return listTemplatesInternal();
        }

        @Override
        public String getAuditLogJson(int maxEntries) {
            enforceManagementCaller();
            return getAuditLogJsonInternal(maxEntries);
        }

        @Override
        @Nullable
        public String resolveAndroidIdForCaller(int callingUid, String callingPackage) {
            // Restricted to system_server / SettingsProvider (SYSTEM_UID).
            if (UserHandle.getAppId(Binder.getCallingUid()) != Process.SYSTEM_UID) {
                throw new SecurityException("Only system_server may query resolveAndroidIdForCaller");
            }
            EvaluationResult res = evaluateInternal(
                    callingUid, callingPackage, Resource.DEVICE_INFO, Operation.READ, "settings.android_id");
            switch (res.action()) {
                case DENY:
                    return "";
                case MOCK:
                    return syntheticAndroidId(res.policy(), res.primaryInstallation());
                case ALLOW:
                case ASK:
                default:
                    return null;
            }
        }

        @Override
        public boolean shouldHideDebugSettingsForCaller(int callingUid, String callingPackage) {
            if (UserHandle.getAppId(Binder.getCallingUid()) != Process.SYSTEM_UID) {
                throw new SecurityException("Only system_server may query shouldHideDebugSettingsForCaller");
            }
            EvaluationResult res = evaluateInternal(
                    callingUid, callingPackage, Resource.DEBUG_SETTINGS, Operation.READ, "settings.debug_flags");
            return res.action() == ResourceRule.Action.DENY || res.action() == ResourceRule.Action.MOCK;
        }

        @Override
        public int evaluateAccess(int callingUid, String callingPackage,
                String resourceName, String operationName, String point) {
            // Only privileged system/APEX/native mediators (system, bluetooth, media, camera,
            // audio, network_stack, or platform/system-signed provider UIDs) may query on behalf
            // of another app.
            final int mediatorUid = Binder.getCallingUid();
            final int mediatorAppId = UserHandle.getAppId(mediatorUid);
            if (!isAuthorizedNativeMediatorAppId(mediatorAppId)) {
                CachedUidIdentity mediatorIdentity = resolveUidIdentity(mediatorUid);
                if (mediatorIdentity == null || !mediatorIdentity.authorizedMediator()) {
                    throw new SecurityException("Unauthorized mediator UID " + mediatorUid);
                }
            }
            final Resource resource;
            final Operation op;
            try {
                resource = Resource.valueOf(resourceName.trim().toUpperCase(Locale.ROOT));
                op = Operation.valueOf(operationName.trim().toUpperCase(Locale.ROOT));
            } catch (IllegalArgumentException | NullPointerException e) {
                return org.mojito.privacy.MojitoPrivacyClient.ACTION_DENY;
            }
            EvaluationResult res = evaluateInternal(
                    callingUid, callingPackage, resource, op, point == null ? "tier2" : point);
            switch (res.action()) {
                case ALLOW:
                    return org.mojito.privacy.MojitoPrivacyClient.ACTION_ALLOW;
                case MOCK:
                    return org.mojito.privacy.MojitoPrivacyClient.ACTION_MOCK;
                case ASK:
                    return org.mojito.privacy.MojitoPrivacyClient.ACTION_ASK;
                case DENY:
                default:
                    return org.mojito.privacy.MojitoPrivacyClient.ACTION_DENY;
            }
        }

        @Override
        public String[] listManagedPackages(int userId) {
            enforceManagementCaller();
            return listManagedPackagesInternal(userId);
        }

        @Override
        public void onShellCommand(
                FileDescriptor in, FileDescriptor out, FileDescriptor err,
                String[] args, ShellCallback callback, ResultReceiver resultReceiver) {
            new MojitoPrivacyShellCommand(MojitoPrivacyService.this)
                    .exec(this, in, out, err, args, callback, resultReceiver);
        }

        @Override
        protected void dump(FileDescriptor fd, PrintWriter pw, String[] args) {
            if (mContext.checkCallingOrSelfPermission(android.Manifest.permission.DUMP)
                    != PackageManager.PERMISSION_GRANTED) {
                pw.println("Permission Denial: can't dump " + SERVICE_NAME);
                return;
            }
            pw.println(getStatusJsonInternal());
        }
    }

    // ---- Atomic PolicyStore persistence ----

    private static final class AtomicFileStorage implements PolicyStore.Storage {
        private final Path mFile;

        AtomicFileStorage(Path file) {
            mFile = file;
        }

        @Override
        public byte[] read() throws IOException {
            if (!Files.exists(mFile)) {
                return null;
            }
            return Files.readAllBytes(mFile);
        }

        @Override
        public void backupBeforeMigration(byte[] data, int schema) throws IOException {
            Files.createDirectories(mFile.getParent());
            Path backup = mFile.resolveSibling(mFile.getFileName() + ".v" + schema + ".bak");
            writeAtomicPath(backup, data);
        }

        @Override
        public void writeAtomic(byte[] data) throws IOException {
            Files.createDirectories(mFile.getParent());
            writeAtomicPath(mFile, data);
        }

        private static void writeAtomicPath(Path target, byte[] data) throws IOException {
            Path tmp = target.resolveSibling(target.getFileName() + ".tmp");
            try (FileChannel ch = FileChannel.open(tmp,
                    StandardOpenOption.CREATE, StandardOpenOption.WRITE,
                    StandardOpenOption.TRUNCATE_EXISTING)) {
                ByteBuffer buf = ByteBuffer.wrap(data);
                while (buf.hasRemaining()) {
                    ch.write(buf);
                }
                ch.force(true);
            }
            Files.move(tmp, target, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
            Path parent = target.getParent();
            if (parent != null) {
                FileDescriptor fd = null;
                try {
                    fd = Os.open(parent.toString(),
                            OsConstants.O_RDONLY | OsConstants.O_CLOEXEC, 0);
                    Os.fsync(fd);
                } catch (ErrnoException e) {
                    Slog.w(TAG, "fsync failed for directory " + parent, e);
                } finally {
                    if (fd != null) {
                        try {
                            Os.close(fd);
                        } catch (ErrnoException ignored) {
                        }
                    }
                }
            }
        }
    }
}
