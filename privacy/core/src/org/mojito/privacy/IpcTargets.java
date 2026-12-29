// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;
import java.util.*;

/** Explicit installation-bound app peers. No name/UID-only or wildcard authority. */
public final class IpcTargets {
    public static final Set<Operation> OPERATIONS = Set.of(Operation.CALL, Operation.DELEGATE);

    private static boolean isHex32(String s) {
        Objects.requireNonNull(s);
        if (s.length() != 32) return false;
        for (int i = 0; i < 32; i++) {
            char c = s.charAt(i);
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        }
        return true;
    }

    public record Target(int uid, String identity) {
        public Target {
            if (uid < 0 || uid % 100000 < 1000 || !isHex32(identity)) {
                throw new IllegalArgumentException("Application UID and installation digest required");
            }
        }
        public byte[] bytes() { return HexFormat.of().parseHex(identity); }
        public String reference() { return uid + "@" + identity; }
    }

    public static Target parse(String text) {
        int at = text.indexOf('@');
        if (at < 0 || text.indexOf('@', at + 1) >= 0) {
            throw new IllegalArgumentException("IPC peer must be uid@installationDigest");
        }
        int uid = Integer.parseInt(text, 0, at, 10);
        Target target = new Target(uid, text.substring(at + 1));
        // Since uid >= 1000 is verified by Target, canonical decimal has no leading '0', '+', or non-ASCII digits.
        if (text.charAt(0) == '0') {
            throw new IllegalArgumentException("Noncanonical IPC peer");
        }
        for (int i = 0; i < at; i++) {
            char c = text.charAt(i);
            if (c < '0' || c > '9') {
                throw new IllegalArgumentException("Noncanonical IPC peer");
            }
        }
        return target;
    }

    public static String reference(int uid, byte[] identity) {
        return new Target(uid, HexFormat.of().formatHex(identity)).reference();
    }

    /** True when a non-User-0 subject targets a User 0 singleton platform low UID (1000..9999, excluding shell 2000). */
    public static boolean isSingletonSystemLowUidPeer(int ownerUid, int targetUid) {
        return ownerUid >= 100000 && targetUid >= 1000 && targetUid < 10000 && targetUid != 2000;
    }

    public static Map<Target, Integer> compile(int owner, Policy policy) {
        ResourceRule callRule = policy.rule(Resource.IPC, Operation.CALL);
        ResourceRule delegateRule = policy.rule(Resource.IPC, Operation.DELEGATE);
        if (!callRule.allowsReal() && !delegateRule.allowsReal()) {
            return Map.of();
        }
        Map<Target, Integer> result = new LinkedHashMap<>();
        compileOperation(owner, callRule, 1, result);
        compileOperation(owner, delegateRule, 2, result);
        if (result.size() > 4096) throw new IllegalArgumentException("Too many IPC peers");
        if (result.size() > 1) {
            Set<Integer> uids = new HashSet<>(result.size() * 2);
            for (Target target : result.keySet()) {
                if (!uids.add(target.uid())) {
                    throw new IllegalArgumentException("Conflicting installation identities for IPC peer");
                }
            }
        }
        return Map.copyOf(result);
    }

    private static void compileOperation(int owner, ResourceRule rule, int bit, Map<Target, Integer> result) {
        if (!rule.allowsReal()) return;
        if (rule.scope().isEmpty()) {
            throw new IllegalArgumentException("IPC requires explicit installation peers");
        }
        for (String reference : rule.scope()) {
            Target target = parse(reference);
            if ((owner != 2000 && target.uid() / 100000 != owner / 100000
                            && !isSingletonSystemLowUidPeer(owner, target.uid()))
                    || target.uid() == owner) {
                throw new IllegalArgumentException("IPC peer must be another subject in the same user");
            }
            result.merge(target, bit, (a, b) -> a | b);
        }
    }

    public static Set<Target> revokedTargets(int owner, Policy before, Policy after) {
        ResourceRule beforeCall = before.rule(Resource.IPC, Operation.CALL);
        ResourceRule afterCall = after.rule(Resource.IPC, Operation.CALL);
        ResourceRule beforeDelegate = before.rule(Resource.IPC, Operation.DELEGATE);
        ResourceRule afterDelegate = after.rule(Resource.IPC, Operation.DELEGATE);
        if (beforeCall.equals(afterCall) && beforeDelegate.equals(afterDelegate)) {
            return Set.of();
        }
        if (!beforeCall.allowsReal() && !beforeDelegate.allowsReal()
                && !afterCall.allowsReal() && !afterDelegate.allowsReal()) {
            return Set.of();
        }
        Map<Target, Integer> next = compile(owner, after);
        Map<Target, Integer> prev = compile(owner, before);
        if (prev.isEmpty()) return Set.of();
        Set<Target> revoked = null;
        for (var entry : prev.entrySet()) {
            if ((next.getOrDefault(entry.getKey(), 0) & entry.getValue()) != entry.getValue()) {
                if (revoked == null) revoked = new LinkedHashSet<>();
                revoked.add(entry.getKey());
            }
        }
        return revoked == null ? Set.of() : Set.copyOf(revoked);
    }

    public static boolean revokes(int owner, Policy before, Policy after) {
        return !revokedTargets(owner, before, after).isEmpty();
    }
}
