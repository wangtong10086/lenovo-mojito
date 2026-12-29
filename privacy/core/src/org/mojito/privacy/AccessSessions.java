// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.*;
import java.util.concurrent.ConcurrentHashMap;

/** Volatile consent leases. A reboot, reinstall or UID retirement cannot restore a lease. */
public final class AccessSessions {
    private record Grant(List<Installation> identities, long session) { }

    private final ConcurrentHashMap<Integer, Long> sessions = new ConcurrentHashMap<>();
    private final Set<Integer> foreground = ConcurrentHashMap.newKeySet();
    /** Immutable per-UID grant maps, updated only under synchronized write methods for lock-free reads. */
    private final ConcurrentHashMap<Integer, Map<ResourceAccess, Grant>> grantsByUid = new ConcurrentHashMap<>();
    private long nextSession;
    private volatile long stateVersion;

    public long stateVersion() { return stateVersion; }

    public synchronized boolean foreground(int uid, boolean value) {
        if (value) {
            if (foreground.contains(uid)) return false;
            long newSession = ++nextSession;
            // Publish bound grants and session BEFORE foreground.add(uid) so lock-free readers
            // observing foreground.contains(uid) always observe the new session and bound grants.
            Map<ResourceAccess, Grant> existing = grantsByUid.get(uid);
            if (existing != null) {
                HashMap<ResourceAccess, Grant> updated = null;
                for (var entry : existing.entrySet()) {
                    Grant grant = entry.getValue();
                    if (grant.session == 0L) {
                        if (updated == null) updated = new HashMap<>(existing);
                        updated.put(entry.getKey(), new Grant(grant.identities, newSession));
                    }
                }
                if (updated != null) {
                    grantsByUid.put(uid, Map.copyOf(updated));
                }
            }
            sessions.put(uid, newSession);
            foreground.add(uid);
            stateVersion++;
            return true;
        }
        if (!foreground.remove(uid)) return false;
        stateVersion++;
        return true;
    }

    public boolean isForeground(int uid) { return foreground.contains(uid); }

    public long session(int uid) { return sessions.getOrDefault(uid, 0L); }

    public synchronized void grant(int uid, Resource resource, Collection<Installation> identities) {
        Operation[] ops = resource.operationsArray;
        List<Installation> copied = List.copyOf(identities);
        long sess = foreground.contains(uid) ? session(uid) : 0L;
        Grant grant = new Grant(copied, sess);
        Map<ResourceAccess, Grant> existing = grantsByUid.get(uid);
        HashMap<ResourceAccess, Grant> updated = existing == null
                ? new HashMap<>(ops.length * 2) : new HashMap<>(existing);
        for (Operation operation : ops) {
            updated.put(ResourceAccess.of(resource, operation), grant);
        }
        grantsByUid.put(uid, Map.copyOf(updated));
        stateVersion++;
    }

    public synchronized void grant(int uid, ResourceAccess access, Collection<Installation> identities) {
        Objects.requireNonNull(access);
        Grant grant = new Grant(List.copyOf(identities), foreground.contains(uid) ? session(uid) : 0L);
        Map<ResourceAccess, Grant> existing = grantsByUid.get(uid);
        if (existing == null) {
            grantsByUid.put(uid, Map.of(access, grant));
        } else {
            HashMap<ResourceAccess, Grant> updated = new HashMap<>(existing);
            updated.put(access, grant);
            grantsByUid.put(uid, Map.copyOf(updated));
        }
        stateVersion++;
    }

    /** A caller with a separate, consumed Activity continuation may issue only this new lease.
     * Reject a concurrent foreground-session change instead of lending it to a later session. */
    public synchronized boolean grantCurrentSession(int uid, ResourceAccess access,
            Collection<Installation> identities, long expectedSession) {
        if (!foreground.contains(uid) || expectedSession == 0L || session(uid) != expectedSession) return false;
        Objects.requireNonNull(access);
        Grant grant = new Grant(List.copyOf(identities), expectedSession);
        Map<ResourceAccess, Grant> existing = grantsByUid.get(uid);
        if (existing == null) {
            grantsByUid.put(uid, Map.of(access, grant));
        } else {
            HashMap<ResourceAccess, Grant> updated = new HashMap<>(existing);
            updated.put(access, grant);
            grantsByUid.put(uid, Map.copyOf(updated));
        }
        stateVersion++;
        return true;
    }

    public synchronized boolean hasActiveOrPendingGrant(int uid, ResourceAccess access,
            Collection<Installation> identities) {
        Map<ResourceAccess, Grant> uidGrants = grantsByUid.get(uid);
        if (uidGrants == null) return false;
        Grant grant = uidGrants.get(access);
        if (grant == null || !grant.identities.equals(identities)) return false;
        return grant.session == 0L || (foreground.contains(uid) && grant.session == session(uid));
    }

    public synchronized void revoke(int uid, ResourceAccess access) {
        Map<ResourceAccess, Grant> existing = grantsByUid.get(uid);
        if (existing == null || !existing.containsKey(access)) return;
        if (existing.size() == 1) {
            grantsByUid.remove(uid);
        } else {
            HashMap<ResourceAccess, Grant> updated = new HashMap<>(existing);
            updated.remove(access);
            grantsByUid.put(uid, Map.copyOf(updated));
        }
        stateVersion++;
    }

    public synchronized void forget(int uid) {
        boolean changed = foreground.remove(uid);
        changed |= sessions.remove(uid) != null;
        changed |= grantsByUid.remove(uid) != null;
        if (changed) stateVersion++;
    }

    /** Lock-free, zero-allocation single-rule activity check matching effective() semantics. */
    public boolean isRuleActive(int uid, List<Installation> identities,
            ResourceAccess access, ResourceRule rule) {
        Objects.requireNonNull(rule);
        ResourceRule.Lifetime lifetime = rule.lifetime();
        if (lifetime == ResourceRule.Lifetime.ALWAYS) return true;
        if (!foreground.contains(uid)) return false;
        if (lifetime != ResourceRule.Lifetime.SESSION) return true;
        Objects.requireNonNull(access);
        long currentSession = sessions.getOrDefault(uid, 0L);
        if (currentSession == 0L) return false;
        Map<ResourceAccess, Grant> uidGrants = grantsByUid.get(uid);
        if (uidGrants == null) return false;
        Grant grant = uidGrants.get(access);
        return grant != null && grant.session == currentSession && grant.identities.equals(identities);
    }

    /** Lock-free, zero-allocation single-rule activity check by (resource, operation). */
    public boolean isRuleActive(int uid, List<Installation> identities,
            Resource resource, Operation operation, ResourceRule rule) {
        return isRuleActive(uid, identities, ResourceAccess.of(resource, operation), rule);
    }

    /** Lock-free, zero-allocation effective single rule matching effective(uid, identities, saved).rule(...). */
    public ResourceRule effectiveRule(int uid, List<Installation> identities,
            Resource resource, Operation operation, ResourceRule rule) {
        return isRuleActive(uid, identities, resource, operation, rule) ? rule : ResourceRule.DENY;
    }

    public Policy effective(int uid, List<Installation> identities, Policy saved) {
        Objects.requireNonNull(saved);
        if (!saved.hasExplicitRules()) return saved;
        boolean fg = foreground.contains(uid);
        long currentSession = 0L;
        Map<ResourceAccess, Grant> uidGrants = null;
        boolean sessionLoaded = false;
        ResourceRule[] mutated = null;
        int count = ResourceAccess.COUNT;
        for (int ord = 0; ord < count; ord++) {
            ResourceRule rule = saved.rawRule(ord);
            if (rule == null) continue;
            ResourceRule.Lifetime lifetime = rule.lifetime();
            if (lifetime == ResourceRule.Lifetime.ALWAYS) continue;
            boolean active = fg;
            if (active && lifetime == ResourceRule.Lifetime.SESSION) {
                if (!sessionLoaded) {
                    currentSession = sessions.getOrDefault(uid, 0L);
                    uidGrants = currentSession != 0L ? grantsByUid.get(uid) : null;
                    sessionLoaded = true;
                }
                Grant grant = uidGrants == null ? null : uidGrants.get(ResourceAccess.ALL[ord]);
                active = grant != null && grant.session == currentSession && grant.identities.equals(identities);
            }
            // FOREGROUND is a persistent permission to use this resource in each foreground session.
            if (!active) {
                if (mutated == null) mutated = saved.cloneRawRules();
                mutated[ord] = ResourceRule.DENY;
            }
        }
        return mutated == null ? saved : Policy.fromFlatRules(mutated, saved.sceneFields());
    }
}
