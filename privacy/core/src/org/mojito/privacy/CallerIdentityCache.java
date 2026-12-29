// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.*;
import java.util.concurrent.ConcurrentHashMap;
import java.util.function.IntPredicate;

/** A PM lookup started before revocation cannot republish its stale identities. */
public final class CallerIdentityCache {
    public static final Comparator<Installation> INSTALLATION_ORDER =
            Comparator.comparingInt((Installation i) -> i.identity().userId())
                    .thenComparing(i -> i.identity().packageName())
                    .thenComparing(i -> i.identity().signerAnchor())
                    .thenComparing(Installation::instance);

    public record Load(int uid, long generation) {}

    public static final class Entry {
        private final int boundUid;
        private final List<Installation> identities;
        private final Map<Installation, Policy> defaults;
        private final byte[] kernelIdentity;
        private final String kernelIdentityHex;
        private final String cachedIpcReference;
        private final String subjectString;
        private final Set<String> packageNames;
        private final int hashCode;

        public Entry(List<Installation> identities, Map<Installation, Policy> defaults) {
            this(-1, identities, defaults);
        }

        Entry(int boundUid, List<Installation> identities, Map<Installation, Policy> defaults) {
            this.boundUid = boundUid;
            this.identities = canonicalize(identities);
            this.defaults = Map.copyOf(defaults);
            if (this.identities.isEmpty()) {
                this.kernelIdentity = null;
                this.kernelIdentityHex = null;
                this.cachedIpcReference = null;
                this.subjectString = "";
                this.packageNames = Set.of();
            } else {
                this.kernelIdentity = computeKernelIdentity(this.identities);
                this.kernelIdentityHex = HexFormat.of().formatHex(this.kernelIdentity);
                this.cachedIpcReference = (boundUid >= 0 && boundUid % 100000 >= 1000)
                        ? (boundUid + "@" + this.kernelIdentityHex) : null;
                this.subjectString = computeSubjectString(this.identities);
                this.packageNames = computePackageNames(this.identities);
            }
            this.hashCode = Objects.hash(this.identities, this.defaults);
        }

        public List<Installation> identities() { return identities; }
        public Map<Installation, Policy> defaults() { return defaults; }

        /** Installation identity, stable across verified signer rotation and list ordering. */
        public byte[] kernelIdentity() {
            if (kernelIdentity == null) throw new IllegalStateException("Unresolved kernel subject");
            return kernelIdentity.clone();
        }

        /** Precomputed lowercase 32-char hex representation of kernelIdentity(). */
        public String kernelIdentityHex() {
            if (kernelIdentityHex == null) throw new IllegalStateException("Unresolved kernel subject");
            return kernelIdentityHex;
        }

        /** Canonical IPC peer reference {@code uid@hexDigest}, zero-allocation for bound UID. */
        public String ipcReference(int uid) {
            if (uid == boundUid && cachedIpcReference != null) {
                return cachedIpcReference;
            }
            if (kernelIdentityHex == null) {
                throw new IllegalStateException("Unresolved kernel subject");
            }
            if (uid < 0 || uid % 100000 < 1000) {
                throw new IllegalArgumentException("Application UID and installation digest required");
            }
            return uid + "@" + kernelIdentityHex;
        }

        /** Allocation-free check against a 16-byte installation kernel digest. */
        public boolean matchesKernelIdentity(byte[] other) {
            return kernelIdentity != null && other != null && Arrays.equals(kernelIdentity, other);
        }

        /** Precomputed canonical audit/proxy subject identifier (sorted packageName@instance). */
        public String subjectString() { return subjectString; }

        /** Precomputed immutable set of package names belonging to this UID entry. */
        public Set<String> packageNames() { return packageNames; }

        @Override
        public boolean equals(Object other) {
            return other instanceof Entry e
                    && identities.equals(e.identities)
                    && defaults.equals(e.defaults);
        }

        @Override
        public int hashCode() { return hashCode; }

        @Override
        public String toString() {
            return "Entry[identities=" + identities + ", defaults=" + defaults + "]";
        }

        private static byte[] computeKernelIdentity(List<Installation> ids) {
            final String joined;
            if (ids.size() == 1) {
                Installation id = ids.get(0);
                joined = id.identity().userId() + ":" + id.identity().packageName() + ":" + id.instance();
            } else {
                Set<String> instances = new TreeSet<>();
                for (Installation id : ids) {
                    instances.add(id.identity().userId() + ":" + id.identity().packageName() + ":" + id.instance());
                }
                joined = String.join("\n", instances);
            }
            try {
                byte[] digest = MessageDigest.getInstance("SHA-256")
                        .digest(joined.getBytes(StandardCharsets.UTF_8));
                return Arrays.copyOf(digest, 16);
            } catch (NoSuchAlgorithmException impossible) {
                throw new AssertionError(impossible);
            }
        }

        private static String computeSubjectString(List<Installation> ids) {
            if (ids.size() == 1) {
                Installation id = ids.get(0);
                return id.identity().packageName() + "@" + id.instance();
            }
            List<String> parts = new ArrayList<>(ids.size());
            for (Installation id : ids) {
                parts.add(id.identity().packageName() + "@" + id.instance());
            }
            Collections.sort(parts);
            return String.join(",", parts);
        }

        private static Set<String> computePackageNames(List<Installation> ids) {
            if (ids.size() == 1) {
                return Set.of(ids.get(0).identity().packageName());
            }
            Set<String> names = new HashSet<>(ids.size());
            for (Installation id : ids) {
                names.add(id.identity().packageName());
            }
            return Set.copyOf(names);
        }
    }

    /** Returns an immutable canonically sorted list of installations without hashing. */
    public static List<Installation> canonicalize(List<Installation> identities) {
        int size = identities.size();
        if (size <= 1) return List.copyOf(identities);
        boolean sorted = true;
        for (int i = 1; i < size; i++) {
            if (INSTALLATION_ORDER.compare(identities.get(i - 1), identities.get(i)) > 0) {
                sorted = false;
                break;
            }
        }
        if (sorted) return List.copyOf(identities);
        List<Installation> copy = new ArrayList<>(identities);
        copy.sort(INSTALLATION_ORDER);
        return List.copyOf(copy);
    }

    private final Map<Integer, Long> generations = new HashMap<>();
    private final ConcurrentHashMap<Integer, Entry> values = new ConcurrentHashMap<>();
    private long nextGeneration;

    private long next() { nextGeneration = Math.incrementExact(nextGeneration); return nextGeneration; }
    public synchronized Load begin(int uid) {
        if (uid < 0) throw new IllegalArgumentException("Invalid UID");
        return new Load(uid, generations.computeIfAbsent(uid, ignored -> next()));
    }
    /** Checks an existing load without creating or advancing any generation. */
    public synchronized boolean isCurrent(Load load) {
        return load != null && Objects.equals(generations.get(load.uid()), load.generation());
    }
    public Entry entry(int uid) { return values.get(uid); }
    public List<Installation> get(int uid) { Entry e = values.get(uid); return e == null ? null : e.identities(); }
    public synchronized boolean publish(Load load, List<Installation> identities) {
        return publish(load, identities, Map.of());
    }
    public synchronized boolean publish(Load load, List<Installation> identities, Map<Installation, Policy> defaults) {
        if (!Objects.equals(generations.get(load.uid()), load.generation())) return false;
        List<Installation> copy = List.copyOf(identities);
        if (copy.isEmpty()) values.remove(load.uid());
        else {
            Entry selected = new Entry(load.uid(), copy, defaults);
            // A successful read-only PM refresh must preserve proofs bound to the
            // current entry. invalidate() removes it before advancing generation,
            // so even identical contents cannot revive a retired entry.
            if (!selected.equals(values.get(load.uid()))) values.put(load.uid(), selected);
        }
        return true;
    }
    public synchronized void invalidate(int uid) { values.remove(uid); generations.put(uid, next()); }
    public synchronized Set<Integer> userSerialsMatching(IntPredicate predicate) {
        Set<Integer> serials = new HashSet<>();
        for (var e : values.entrySet()) {
            if (predicate.test(e.getKey())) {
                List<Installation> ids = e.getValue().identities();
                if (!ids.isEmpty()) serials.add(ids.get(0).identity().userId());
            }
        }
        return serials;
    }
    public synchronized void invalidateMatching(IntPredicate predicate) {
        for (int uid : new ArrayList<>(generations.keySet())) if (predicate.test(uid)) invalidate(uid);
    }
}
