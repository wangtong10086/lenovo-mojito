// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.io.*;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.*;
import java.util.concurrent.ConcurrentHashMap;

/** Schema 5 preserves installation scene data independently of the schema-4 operation grants. */
public final class PolicyStore {
    public interface Storage {
        byte[] read() throws IOException;
        void writeAtomic(byte[] data) throws IOException;
        void backupBeforeMigration(byte[] data, int schema) throws IOException;
    }
    public record Snapshot(long version, Policy policy, boolean healthy, boolean confirmationPending) {
        public Snapshot(long version, Policy policy, boolean healthy) { this(version, policy, healthy, false); }
    }
    private record StoreState(long version, boolean healthy,
            Map<Installation, Policy> policies, Map<Identity, Policy> legacy) {}
    private record CachedExecution(Map<Installation, Policy> defaultsRef, Snapshot snapshot, long storeVersion) {}

    private static final int MAX_FAST_EXECUTIONS = 2048;
    private static final Class<?> IMMUTABLE_EMPTY_MAP = Map.of().getClass();
    private static final Class<?> IMMUTABLE_EMPTY_LIST = List.of().getClass();

    private final Storage storage;
    private Map<Installation,Policy> policies = Map.of();
    private Map<Identity,Policy> legacy = Map.of();
    private Set<ResourceAccess> capabilities = Set.of();
    private long version;
    private boolean healthy = true;
    private volatile StoreState state = new StoreState(0L, true, Map.of(), Map.of());
    private record Execution(Map<Installation,Policy> defaults, Snapshot snapshot,
            Map<ResourceAccess,Long> operations) {}
    private final Map<Set<Installation>,Execution> executions = new HashMap<>();
    private final ConcurrentHashMap<List<Installation>, CachedExecution> fastExecutions = new ConcurrentHashMap<>();
    private long executionSequence;

    private static boolean isImmutableList(Collection<?> c) {
        if (!(c instanceof List<?>)) return false;
        Class<?> cls = c.getClass();
        return cls == IMMUTABLE_EMPTY_LIST || cls.getName().startsWith("java.util.ImmutableCollections$");
    }

    private static boolean isImmutableMap(Map<?, ?> m) {
        if (m == null) return false;
        Class<?> cls = m.getClass();
        return cls == IMMUTABLE_EMPTY_MAP || cls.getName().startsWith("java.util.ImmutableCollections$");
    }

    private void publishStateLocked() {
        this.state = new StoreState(version, healthy, policies, legacy);
    }

    private PolicyStore() { storage=null; }
    public PolicyStore(Storage storage) { this(storage, Resource.shippedV3Operations()); }
    public PolicyStore(Storage storage, Set<ResourceAccess> currentCapabilities) {
        this.storage = storage;
        try {
            byte[] bytes = storage.read();
            if (bytes == null) { capabilities = Set.copyOf(currentCapabilities); publishStateLocked(); return; }
            int schema = decode(bytes);
            boolean changed = reconcileCapabilities(currentCapabilities);
            if (schema < 5 || changed) {
                storage.backupBeforeMigration(bytes, schema);
                storage.writeAtomic(encode(version, policies, legacy, capabilities));
            }
        } catch (IOException | RuntimeException e) { healthy = false; }
        publishStateLocked();
    }
    private boolean reconcileCapabilities(Set<ResourceAccess> current) {
        boolean changed = !capabilities.equals(current);
        Map<Installation,Policy> entries = new HashMap<>(policies);
        Map<Identity,Policy> pending = new HashMap<>(legacy);
        for (var entry : policies.entrySet()) {
            Set<ResourceAccess> unproven = new HashSet<>();
            Policy ceiling = pending.getOrDefault(entry.getKey().identity(), Policy.DEFAULT);
            for (var rule : entry.getValue().operationRules().entrySet()) {
                if (!capabilities.contains(rule.getKey()) &&
                        (rule.getValue().action() == ResourceRule.Action.ALLOW ||
                         rule.getValue().action() == ResourceRule.Action.MOCK)) {
                    unproven.add(rule.getKey());
                    ResourceRule old = ceiling.operationRules().get(rule.getKey());
                    ceiling = ceiling.with(rule.getKey(), old == null ? rule.getValue() : old.restrict(rule.getValue()));
                }
            }
            if (!unproven.isEmpty()) {
                entries.put(entry.getKey(), entry.getValue().without(unproven));
                pending.put(entry.getKey().identity(), ceiling); changed = true;
            }
        }
        policies = Map.copyOf(entries); legacy = Map.copyOf(pending);
        capabilities = Set.copyOf(current);
        return changed;
    }
    public int storageSchema() { return 5; }
    public Set<ResourceAccess> pendingOperations(Collection<Installation> identities) {
        StoreState s = this.state;
        Set<ResourceAccess> result = new HashSet<>();
        for (Installation id : identities) {
            Policy pending = s.legacy().get(id.identity());
            if (pending != null) result.addAll(pending.operationRules().keySet());
        }
        return Set.copyOf(result);
    }
    public long version() { return state.version(); }
    public boolean healthy() { return state.healthy(); }
    public Set<Identity> knownIdentities() {
        StoreState s = this.state;
        Set<Identity> result = new HashSet<>(s.legacy().keySet());
        for (Installation id : s.policies().keySet()) result.add(id.identity());
        return Set.copyOf(result);
    }
    public Map<Installation,Policy> entries() { return state.policies(); }

    /** All shared-UID members are updated together after explicit manager consent. */
    public synchronized long update(Collection<Installation> identities, Policy policy,
            long expectedVersion) throws IOException {
        return update(identities, policy, policy.operationRules().keySet(), expectedVersion);
    }
    public synchronized long update(Collection<Installation> identities, Policy policy,
            Set<ResourceAccess> confirmed, long expectedVersion) throws IOException {
        if (!healthy) throw new IOException("Policy storage needs recovery");
        if (expectedVersion != version) throw new ConcurrentModificationException("Stale policy version");
        if (identities.isEmpty()) throw new IllegalArgumentException("No installed identity");
        Map<Installation,Policy> next = new HashMap<>(policies);
        Map<Identity,Policy> pending = new HashMap<>(legacy);
        for (Installation id : identities) {
            // Retire prior installations of this package; no grant can follow UID reuse.
            next.keySet().removeIf(old -> old.identity().equals(id.identity()) && !old.equals(id));
            next.put(id, policy);
            Policy previous = pending.get(id.identity());
            if (previous != null) {
                Policy remaining = previous.without(confirmed);
                if (remaining.operationRules().isEmpty()) pending.remove(id.identity());
                else pending.put(id.identity(), remaining);
            }
        }
        if (next.size() + pending.size() > 10000) throw new IOException("Too many policies");
        long newVersion = Math.addExact(version, 1);
        storage.writeAtomic(encode(newVersion, next, pending, capabilities));
        policies = Map.copyOf(next); legacy = Map.copyOf(pending); version = newVersion;
        publishStateLocked();
        fastExecutions.clear();
        refreshExecutions();
        return version;
    }
    public Snapshot snapshot(Collection<Installation> identities, boolean resolved) {
        return snapshot(identities, resolved, Map.of());
    }
    public Snapshot snapshot(Collection<Installation> identities, boolean resolved,
            Map<Installation,Policy> defaults) {
        return snapshotFromState(this.state, identities, resolved, defaults);
    }
    private static Snapshot snapshotFromState(StoreState s, Collection<Installation> identities,
            boolean resolved, Map<Installation, Policy> defaults) {
        if (!s.healthy() || !resolved || identities == null || identities.isEmpty())
            return new Snapshot(s.version(), Policy.LOCKDOWN, s.healthy(), !s.legacy().isEmpty());
        if (s.policies().isEmpty() && s.legacy().isEmpty() && defaults.isEmpty()) {
            return new Snapshot(s.version(), Policy.DEFAULT, true, false);
        }
        if (identities.size() == 1) {
            Installation id = (identities instanceof List<Installation> list)
                    ? list.get(0)
                    : identities.iterator().next();
            Policy selected = s.policies().getOrDefault(id, Policy.DEFAULT);
            Policy def = defaults.get(id);
            if (def != null) selected = selected.withDefaults(def);
            else if (!selected.equals(Policy.DEFAULT)) selected = selected.withDefaults(Policy.DEFAULT);
            Policy previous = s.legacy().get(id.identity());
            boolean pending = false;
            if (previous != null) { selected = selected.restrictConfigured(previous); pending = true; }
            return new Snapshot(s.version(), selected, true, pending);
        }
        List<Policy> memberPolicies = new ArrayList<>(identities.size());
        boolean pending = false;
        for (Installation id : identities) {
            Policy selected = s.policies().getOrDefault(id, Policy.DEFAULT);
            Policy def = defaults.get(id);
            if (def != null) selected = selected.withDefaults(def);
            else if (!selected.equals(Policy.DEFAULT)) selected = selected.withDefaults(Policy.DEFAULT);
            Policy previous = s.legacy().get(id.identity());
            if (previous != null) { selected = selected.restrictConfigured(previous); pending = true; }
            memberPolicies.add(selected);
        }
        return new Snapshot(s.version(), Policy.restrictAll(memberPolicies), true, pending);
    }
    /** Runtime generations belong to an installation group, not another app's save. */
    public Snapshot executionSnapshot(Collection<Installation> identities, boolean resolved,
            Map<Installation,Policy> defaults) {
        if (!resolved || identities == null || identities.isEmpty()) return snapshot(identities, resolved, defaults);
        boolean cacheable = isImmutableList(identities) && isImmutableMap(defaults);
        if (cacheable) {
            @SuppressWarnings("unchecked")
            List<Installation> listKey = (List<Installation>) identities;
            CachedExecution cached = fastExecutions.get(listKey);
            StoreState s = this.state;
            if (cached != null && cached.storeVersion() == s.version() && cached.defaultsRef() == defaults) {
                return cached.snapshot();
            }
        }
        return executionSnapshotSlow(identities, defaults, cacheable);
    }
    private synchronized Snapshot executionSnapshotSlow(Collection<Installation> identities,
            Map<Installation, Policy> defaults, boolean cacheable) {
        Set<Installation> key = Set.copyOf(identities);
        Execution previous = executions.get(key);
        // Successful writes refresh every cached group under this same store monitor.
        final Execution current;
        if (previous != null && previous.defaults().equals(defaults)) {
            current = previous;
        } else {
            Snapshot selected = snapshotFromState(this.state, identities, true, defaults);
            current = nextExecution(previous, selected, defaults);
            executions.put(key, current);
        }
        if (cacheable) {
            if (fastExecutions.size() >= MAX_FAST_EXECUTIONS) fastExecutions.clear();
            @SuppressWarnings("unchecked")
            List<Installation> listKey = (List<Installation>) identities;
            fastExecutions.put(listKey, new CachedExecution(defaults, current.snapshot(), version));
        }
        return current.snapshot();
    }
    /** An uninterrupted operation may retain work across unrelated rules in the same app. */
    public synchronized boolean operationCurrent(Collection<Installation> identities,
            Map<Installation,Policy> defaults, ResourceAccess access, long capturedVersion) {
        Snapshot current = executionSnapshot(identities, true, defaults);
        Execution execution = executions.get(Set.copyOf(identities));
        return capturedVersion <= current.version()
                && capturedVersion >= execution.operations().get(access);
    }
    private Execution nextExecution(Execution previous, Snapshot selected,
            Map<Installation,Policy> defaults) {
        executionSequence = Math.max(executionSequence, version);
        Snapshot old = previous == null ? null : previous.snapshot();
        boolean same = old != null && old.policy().equals(selected.policy())
                && old.healthy() == selected.healthy()
                && old.confirmationPending() == selected.confirmationPending();
        if (same) return previous.defaults().equals(defaults) ? previous
                : new Execution(Map.copyOf(defaults), old, previous.operations());
        long generation = Math.max(executionSequence, version);
        if (old != null && generation <= old.version()) {
            generation = (executionSequence = Math.addExact(old.version(), 1));
        } else {
            executionSequence = generation;
        }
        Map<ResourceAccess,Long> operations = new HashMap<>(ResourceAccess.COUNT * 2);
        for (int i = 0; i < ResourceAccess.COUNT; i++) {
            ResourceAccess access = ResourceAccess.ALL[i];
            operations.put(access, old != null && old.policy().ruleByOrdinal(i).equals(selected.policy().ruleByOrdinal(i))
                    && old.healthy() == selected.healthy() && old.confirmationPending() == selected.confirmationPending()
                    ? previous.operations().get(access) : generation);
        }
        return new Execution(Map.copyOf(defaults), new Snapshot(generation, selected.policy(),
                selected.healthy(), selected.confirmationPending()), Map.copyOf(operations));
    }
    private void refreshExecutions() {
        // Observe every successful write, even if DENY is restored before runtime reads it.
        // Failed atomic writes leave both persisted and runtime generations untouched.
        executions.replaceAll((ids, old) -> nextExecution(old, snapshotFromState(this.state, ids, true, old.defaults()), old.defaults()));
    }
    /** PM-confirmed uninstall/user removal only. Never called for a stopped or locked user. */
    public synchronized long retirePackage(int userSerial, String packageName,
            Set<String> survivingInstances) throws IOException {
        return retire(id -> id.identity().userId() == userSerial && id.identity().packageName().equals(packageName)
                        && !survivingInstances.contains(id.instance()),
                id -> id.userId() == userSerial && id.packageName().equals(packageName) && survivingInstances.isEmpty());
    }
    public synchronized long retainUserInstallations(int userSerial,
            Map<String,Set<String>> installedInstances) throws IOException {
        return retainUserInstallations(userSerial, installedInstances, version);
    }
    public synchronized long retainUserInstallations(int userSerial,
            Map<String,Set<String>> installedInstances, long expectedVersion) throws IOException {
        if (version != expectedVersion) throw new ConcurrentModificationException("Policy changed during PM enumeration");
        return retire(id -> id.identity().userId() == userSerial
                        && !installedInstances.getOrDefault(id.identity().packageName(), Set.of()).contains(id.instance()),
                id -> id.userId() == userSerial && !installedInstances.containsKey(id.packageName()));
    }
    public synchronized long retainUsers(Set<Integer> survivingSerials) throws IOException {
        return retainUsers(survivingSerials,version);
    }
    public synchronized long retainUsers(Set<Integer> survivingSerials,long expectedVersion) throws IOException {
        if(version!=expectedVersion)throw new ConcurrentModificationException("Policy changed during user enumeration");
        return retire(id -> !survivingSerials.contains(id.identity().userId()),
                id -> !survivingSerials.contains(id.userId()));
    }
    private long retire(java.util.function.Predicate<Installation> installed,
            java.util.function.Predicate<Identity> unconfirmed) throws IOException {
        if (!healthy) throw new IOException("Policy storage needs recovery");
        Map<Installation,Policy> next = new HashMap<>(policies);
        Map<Identity,Policy> pending = new HashMap<>(legacy);
        boolean changed = next.keySet().removeIf(installed);
        changed |= pending.keySet().removeIf(unconfirmed);
        if (!changed) return version;
        long newVersion = Math.addExact(version, 1);
        storage.writeAtomic(encode(newVersion, next, pending, capabilities));
        policies = Map.copyOf(next); legacy = Map.copyOf(pending); version = newVersion;
        publishStateLocked();
        fastExecutions.clear();
        refreshExecutions();
        return version;
    }
    private static byte[] hash(byte[] bytes) {
        try { return MessageDigest.getInstance("SHA-256").digest(bytes); }
        catch (NoSuchAlgorithmException e) { throw new AssertionError(e); }
    }
    private static void identity(DataOutputStream out, Identity id) throws IOException {
        out.writeInt(id.userId()); out.writeUTF(id.packageName()); out.writeUTF(id.signerAnchor());
    }
    private static Identity identity(DataInputStream in) throws IOException {
        return new Identity(in.readInt(), in.readUTF(), in.readUTF());
    }
    private static int count(DataInputStream in, int maximum) throws IOException {
        int n = in.readInt(); if (n < 0 || n > maximum) throw new IOException("Invalid count"); return n;
    }
    private static void strings(DataOutputStream out, Set<String> values) throws IOException {
        out.writeInt(values.size()); for (String v : new TreeSet<>(values)) out.writeUTF(v);
    }
    private static Set<String> strings(DataInputStream in) throws IOException {
        int n = count(in, 4096); Set<String> result = new HashSet<>();
        for (int i = 0; i < n; i++) if (!result.add(in.readUTF())) throw new IOException("Duplicate scope");
        return result;
    }
    private static void policy(DataOutputStream out, Policy policy, int schema) throws IOException {
        Map<ResourceAccess, ResourceRule> opRules = policy.operationRules();
        out.writeInt(opRules.size());
        for (Resource resource : Resource.ALL) for (Operation operation : Operation.ALL) {
            if (!resource.supportsOperation(operation)) continue;
            ResourceRule rule = policy.rawRule(ResourceAccess.ordinalOf(resource, operation));
            if (rule == null) continue;
            out.writeUTF(resource.name()); out.writeUTF(operation.name());
            out.writeUTF(rule.action().name()); out.writeUTF(rule.lifetime().name());
            strings(out, rule.scope()); out.writeInt(rule.mock().size());
            for (var entry : new TreeMap<>(rule.mock()).entrySet()) { out.writeUTF(entry.getKey()); out.writeUTF(entry.getValue()); }
        }
        if (schema >= 5) {
            out.writeInt(policy.sceneFields().size());
            for (var entry : new TreeMap<>(policy.sceneFields()).entrySet()) {
                out.writeUTF(entry.getKey()); out.writeUTF(entry.getValue());
            }
        }
    }
    private static Policy policy(DataInputStream in, int schema) throws IOException {
        int n = count(in, Resource.ALL.length * Operation.ALL.length);
        var rules = new HashMap<ResourceAccess,ResourceRule>();
        for (int i = 0; i < n; i++) {
            Resource resource = Resource.valueOf(in.readUTF());
            Set<Operation> operations = schema == 2 ? resource.legacyV2Operations() : Set.of(Operation.valueOf(in.readUTF()));
            ResourceRule.Action action = ResourceRule.Action.valueOf(in.readUTF());
            ResourceRule.Lifetime lifetime = ResourceRule.Lifetime.valueOf(in.readUTF());
            Set<String> scope = strings(in); int fields = count(in, 64);
            Map<String,String> mock = new HashMap<>();
            for (int j = 0; j < fields; j++) if (mock.put(in.readUTF(), in.readUTF()) != null)
                throw new IOException("Duplicate Mock field");
            for (Operation op : operations)
                if (rules.put(ResourceAccess.of(resource, op), new ResourceRule(action, lifetime, scope, mock)) != null)
                    throw new IOException("Duplicate resource operation");
        }
        Map<String,String> scene=new HashMap<>();
        if(schema>=5) {
            int fields=count(in,64);
            for(int i=0;i<fields;i++)if(scene.put(in.readUTF(),in.readUTF())!=null)
                throw new IOException("Duplicate scene field");
        }
        return Policy.fromOperations(rules,scene);
    }
    private static byte[] encode(long version, Map<Installation,Policy> entries,
            Map<Identity,Policy> legacy, Set<ResourceAccess> capabilities) throws IOException {
        return encode(version,entries,legacy,capabilities,5);
    }
    private static byte[] encode(long version, Map<Installation,Policy> entries,
            Map<Identity,Policy> legacy, Set<ResourceAccess> capabilities, int schema) throws IOException {
        ByteArrayOutputStream buffer = new ByteArrayOutputStream();
        DataOutputStream out = new DataOutputStream(buffer);
        out.writeInt(0x58453137); out.writeInt(schema); out.writeLong(version);
        if(schema>=4){
            out.writeInt(capabilities.size());
            for (Resource resource : Resource.ALL) for (Operation operation : Operation.ALL)
                if (resource.supportsOperation(operation) && capabilities.contains(ResourceAccess.of(resource, operation))) {
                    out.writeUTF(resource.name()); out.writeUTF(operation.name());
                }
        }
        out.writeInt(entries.size());
        Comparator<Identity> order = Comparator.comparingInt(Identity::userId)
                .thenComparing(Identity::packageName).thenComparing(Identity::signerAnchor);
        List<Installation> keys = new ArrayList<>(entries.keySet());
        keys.sort(Comparator.comparing(Installation::identity, order).thenComparing(Installation::instance));
        for (Installation id : keys) { identity(out, id.identity()); out.writeUTF(id.instance()); policy(out, entries.get(id), schema); }
        out.writeInt(legacy.size()); List<Identity> old = new ArrayList<>(legacy.keySet()); old.sort(order);
        for (Identity id : old) { identity(out, id); policy(out, legacy.get(id), schema); }
        out.flush(); if (buffer.size() > 32*1024*1024 - 32) throw new IOException("Policy store capacity exceeded");
        byte[] payload = buffer.toByteArray(); buffer.write(hash(payload)); return buffer.toByteArray();
    }
    /** The installed v3 service must still boot if its signed recovery bundle is restored. */
    public static byte[] legacyProjection(byte[] current) throws IOException {
        PolicyStore parsed=new PolicyStore();
        if(parsed.decode(current)<4)throw new IOException("Expected capability-bound store");
        Map<Installation,Policy> entries=new HashMap<>();Map<Identity,Policy> pending=new HashMap<>();
        parsed.policies.forEach((id,policy)->entries.put(id,legacyPolicy(policy)));
        parsed.legacy.forEach((id,policy)->pending.put(id,legacyPolicy(policy)));
        return encode(parsed.version,entries,pending,Set.of(),3);
    }
    private static Policy legacyPolicy(Policy policy){
        Map<ResourceAccess,ResourceRule> rules=new HashMap<>();
        policy.operationRules().forEach((access,rule)->{
            if(access.resource().legacyV2Operations().contains(access.operation()))rules.put(access,rule);
        });
        return Policy.fromOperations(rules);
    }
    private int decode(byte[] bytes) throws IOException {
        if (bytes.length < 52 || bytes.length > 32*1024*1024) throw new IOException("Invalid store length");
        byte[] payload = Arrays.copyOf(bytes, bytes.length - 32);
        if (!MessageDigest.isEqual(hash(payload), Arrays.copyOfRange(bytes, payload.length, bytes.length)))
            throw new IOException("Store checksum mismatch");
        DataInputStream in = new DataInputStream(new ByteArrayInputStream(payload));
        if (in.readInt() != 0x58453137) throw new IOException("Unknown store magic");
        int schema = in.readInt(); if (schema < 1 || schema > 5) throw new IOException("Unknown store schema");
        long v = in.readLong(); if (v < 0) throw new IOException("Invalid version");
        Set<ResourceAccess> recorded = Resource.shippedV3Operations();
        if (schema >= 4) {
            recorded = new HashSet<>();
            int n = count(in, Resource.ALL.length * Operation.ALL.length);
            for (int i = 0; i < n; i++)
                if (!recorded.add(ResourceAccess.of(Resource.valueOf(in.readUTF()), Operation.valueOf(in.readUTF()))))
                    throw new IOException("Duplicate adapter operation");
        }
        int n = count(in, 10000);
        Map<Installation,Policy> parsed = new HashMap<>(); Map<Identity,Policy> pending = new HashMap<>();
        for (int i = 0; i < n; i++) {
            Identity id = identity(in);
            if (schema == 1) {
                Policy old = Policy.legacy(in.readBoolean(), in.readBoolean(), in.readBoolean(),
                        in.readBoolean(), strings(in), in.readBoolean(), strings(in), in.readBoolean(), strings(in));
                if (pending.put(id, old) != null) throw new IOException("Duplicate legacy identity");
            } else {
                Installation installed = new Installation(id, in.readUTF());
                if (parsed.put(installed, policy(in, schema)) != null) throw new IOException("Duplicate installation");
            }
        }
        if (schema >= 2) {
            int oldCount = count(in, 10000 - n);
            for (int i = 0; i < oldCount; i++) if (pending.put(identity(in), policy(in, schema)) != null)
                throw new IOException("Duplicate legacy identity");
        }
        if (in.available() != 0) throw new IOException("Trailing store data");
        policies = Map.copyOf(parsed); legacy = Map.copyOf(pending); version = v; capabilities = Set.copyOf(recorded);
        return schema;
    }
}
