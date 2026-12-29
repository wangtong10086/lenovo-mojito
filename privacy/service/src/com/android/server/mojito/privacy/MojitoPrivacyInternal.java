// SPDX-License-Identifier: Apache-2.0
package com.android.server.mojito.privacy;

import android.accounts.Account;
import android.annotation.Nullable;
import android.content.ClipData;
import android.location.Location;

import org.mojito.privacy.Operation;
import org.mojito.privacy.Resource;
import org.mojito.privacy.ResourceRule;

/**
 * LocalServices interface exposed by {@link MojitoPrivacyService} to system_server
 * enforcement hooks (ClipboardService, LocationManagerService, AccountManagerService,
 * PackageManager ComputerEngine, and Tier-2 privacy adapters).
 */
public abstract class MojitoPrivacyInternal {
    /** Returns true if native privacy enforcement is enabled on this build. */
    public abstract boolean isEnabled();

    /**
     * Returns true if {@code callingUid} belongs to a fixed platform-signed OS role
     * (system_server, SystemUI, Settings, PermissionController, Launcher3, LenovoParts, etc.)
     * that is exempt from app-level ASK/DENY/MOCK rules for internal OS operation.
     */
    public abstract boolean isExemptOsRole(int callingUid, @Nullable String callingPackage);

    /**
     * Evaluates the effective {@link ResourceRule.Action} for a caller/resource/operation
     * and records an audit event. Fail-closed on corrupt policy or unresolved caller.
     */
    public abstract ResourceRule.Action evaluate(
            int callingUid,
            @Nullable String callingPackage,
            Resource resource,
            Operation operation,
            String point);

    /**
     * Mediates {@code ClipboardService.getPrimaryClip}: returns {@code realClip} on ALLOW/ASK,
     * synthetic {@link ClipData} on MOCK, or {@code null} on DENY.
     */
    @Nullable
    public abstract ClipData filterPrimaryClip(
            int callingUid,
            @Nullable String callingPackage,
            @Nullable ClipData realClip);

    /**
     * Mediates {@code LocationManagerService.getLastLocation}: returns {@code realLocation} on
     * ALLOW/ASK, deterministic synthetic {@link Location} from {@code MockEnvironment} on MOCK,
     * or {@code null} on DENY.
     */
    @Nullable
    public abstract Location filterLastLocation(
            int callingUid,
            @Nullable String callingPackage,
            String provider,
            @Nullable Location realLocation);

    /**
     * Mediates {@code AccountManagerService.getAccountsAsUser}: returns {@code realAccounts} on
     * ALLOW/ASK, empty array on DENY, or synthetic placeholder account array on MOCK.
     */
    public abstract Account[] filterAccounts(
            int callingUid,
            @Nullable String callingPackage,
            @Nullable Account[] realAccounts);

    /**
     * Mediates {@code ComputerEngine.shouldFilterApplication}: returns {@code true} when
     * {@code targetPackage} should be hidden from {@code callingUid} under PACKAGES/DISCOVER
     * DENY or MOCK rules (caller always sees itself and fixed system infrastructure packages).
     */
    public abstract boolean shouldFilterPackage(
            int callingUid,
            int userId,
            String targetPackage);
}
