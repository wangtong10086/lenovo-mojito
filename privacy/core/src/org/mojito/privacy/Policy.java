// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.*;

/** Immutable per-installation resource policy. Missing entries deny and request consent. */
public final class Policy {
    private static final int COUNT = ResourceAccess.COUNT;
    private static final Resource[] LEGACY_RESOURCES = {
            Resource.NETWORK, Resource.CLIPBOARD, Resource.DEBUG_SETTINGS,
            Resource.PACKAGES, Resource.CONTACTS, Resource.FILES
    };

    private final ResourceRule[] rulesByOrdinal;
    private final Map<String, String> sceneFields;
    private final int cachedHashCode;
    private final boolean hasExplicitRules;
    private volatile Map<ResourceAccess, ResourceRule> cachedOperationRules;

    /** Synthetic configuration is data, independent of active grants and their lifetimes. */
    public Map<String, String> sceneFields() { return sceneFields; }

    public Map<ResourceAccess, ResourceRule> operationRules() {
        Map<ResourceAccess, ResourceRule> map = cachedOperationRules;
        if (map != null) return map;
        if (!hasExplicitRules) {
            cachedOperationRules = Map.of();
            return Map.of();
        }
        int size = 0;
        for (int i = 0; i < COUNT; i++) {
            if (rulesByOrdinal[i] != null) size++;
        }
        @SuppressWarnings("unchecked")
        Map.Entry<ResourceAccess, ResourceRule>[] entries = new Map.Entry[size];
        int idx = 0;
        for (int i = 0; i < COUNT; i++) {
            ResourceRule r = rulesByOrdinal[i];
            if (r != null) {
                entries[idx++] = Map.entry(ResourceAccess.ALL[i], r);
            }
        }
        map = Map.ofEntries(entries);
        cachedOperationRules = map;
        return map;
    }

    /** Used only when importing a resource-wide policy or displaying its restrictive summary. */
    public Map<Resource, ResourceRule> rules() {
        if (!hasExplicitRules) return Map.of();
        EnumMap<Resource, ResourceRule> result = null;
        for (int r = 0; r < Resource.ALL.length; r++) {
            int start = ResourceAccess.RESOURCE_START[r];
            int end = ResourceAccess.RESOURCE_END[r];
            boolean any = false;
            for (int i = start; i < end; i++) {
                if (rulesByOrdinal[i] != null) {
                    any = true;
                    break;
                }
            }
            if (any) {
                if (result == null) result = new EnumMap<>(Resource.class);
                Resource resource = Resource.ALL[r];
                result.put(resource, ResourceRule.restrictRange(rulesByOrdinal, start, end));
            }
        }
        return result == null ? Map.of() : Map.copyOf(result);
    }

    public Policy(Map<Resource, ResourceRule> resources) {
        Objects.requireNonNull(resources);
        ResourceRule[] arr = new ResourceRule[COUNT];
        if (!resources.isEmpty()) {
            for (var entry : resources.entrySet()) {
                Resource resource = Objects.requireNonNull(entry.getKey());
                ResourceRule rule = Objects.requireNonNull(entry.getValue());
                int start = ResourceAccess.RESOURCE_START[resource.ordinal()];
                int end = ResourceAccess.RESOURCE_END[resource.ordinal()];
                for (int ord = start; ord < end; ord++) {
                    validateEntry(ResourceAccess.ALL[ord], rule);
                    arr[ord] = rule;
                }
            }
        }
        this.rulesByOrdinal = arr;
        this.sceneFields = MockEnvironment.mergeRuleFields(Map.of(), arr);
        int mapHash = 0;
        boolean explicit = false;
        for (int i = 0; i < COUNT; i++) {
            ResourceRule r = arr[i];
            if (r != null) {
                explicit = true;
                mapHash += ResourceAccess.ALL_HASHES[i] ^ r.hashCode();
            }
        }
        this.hasExplicitRules = explicit;
        this.cachedHashCode = 31 * (31 + mapHash) + this.sceneFields.hashCode();
    }

    private Policy(Map<ResourceAccess, ResourceRule> rules, Map<String, String> savedScene) {
        Objects.requireNonNull(rules);
        Objects.requireNonNull(savedScene);
        ResourceRule[] arr = new ResourceRule[COUNT];
        if (!rules.isEmpty()) {
            for (var entry : rules.entrySet()) {
                ResourceAccess access = Objects.requireNonNull(entry.getKey());
                ResourceRule rule = Objects.requireNonNull(entry.getValue());
                validateEntry(access, rule);
                arr[access.ordinal()] = rule;
            }
        }
        this.rulesByOrdinal = arr;
        this.sceneFields = MockEnvironment.mergeRuleFields(savedScene, arr);
        int mapHash = 0;
        boolean explicit = false;
        for (int i = 0; i < COUNT; i++) {
            ResourceRule r = arr[i];
            if (r != null) {
                explicit = true;
                mapHash += ResourceAccess.ALL_HASHES[i] ^ r.hashCode();
            }
        }
        this.hasExplicitRules = explicit;
        this.cachedHashCode = 31 * (31 + mapHash) + this.sceneFields.hashCode();
    }

    private Policy(ResourceRule[] validatedRules, Map<String, String> validatedScene, boolean trusted) {
        this.rulesByOrdinal = validatedRules;
        this.sceneFields = validatedScene;
        int mapHash = 0;
        boolean explicit = false;
        for (int i = 0; i < COUNT; i++) {
            ResourceRule r = validatedRules[i];
            if (r != null) {
                explicit = true;
                mapHash += ResourceAccess.ALL_HASHES[i] ^ r.hashCode();
            }
        }
        this.hasExplicitRules = explicit;
        this.cachedHashCode = 31 * (31 + mapHash) + validatedScene.hashCode();
    }

    public static Policy fromOperations(Map<ResourceAccess, ResourceRule> rules) {
        return new Policy(rules, Map.of());
    }

    static Policy fromOperations(Map<ResourceAccess, ResourceRule> rules, Map<String, String> scene) {
        return new Policy(rules, scene);
    }

    static Policy fromFlatRules(ResourceRule[] validatedRules, Map<String, String> validatedScene) {
        return new Policy(validatedRules, validatedScene, true);
    }

    public Policy withScene(Map<String, String> fields) {
        Objects.requireNonNull(fields);
        MockEnvironment.validateFields(fields);
        Map<String, String> immutableFields = fields.isEmpty() ? Map.of() : Map.copyOf(fields);
        ResourceRule[] copy = rulesByOrdinal.clone();
        for (int i = 0; i < COUNT; i++) {
            ResourceRule rule = copy[i];
            if (rule != null && rule.action() == ResourceRule.Action.MOCK
                    && MockEnvironment.supports(ResourceAccess.ALL[i].resource())) {
                if (rule.lifetime() == ResourceRule.Lifetime.ALWAYS
                        && rule.scope().isEmpty() && immutableFields.isEmpty()) {
                    copy[i] = ResourceRule.MOCK;
                } else {
                    copy[i] = new ResourceRule(rule.action(), rule.lifetime(), rule.scope(), immutableFields);
                }
            }
        }
        return new Policy(copy, immutableFields, true);
    }

    private static void validateEntry(ResourceAccess access, ResourceRule rule) {
        if (rule.action() == ResourceRule.Action.MOCK
                && !access.resource().supportsMock(access.operation())) {
            throw new IllegalArgumentException("Resource has no Mock result: " + access.resource());
        }
    }

    @Override
    public boolean equals(Object other) {
        if (this == other) return true;
        return other instanceof Policy p
                && cachedHashCode == p.cachedHashCode
                && Arrays.equals(rulesByOrdinal, p.rulesByOrdinal)
                && sceneFields.equals(p.sceneFields);
    }

    @Override
    public int hashCode() { return cachedHashCode; }

    public static final Policy DEFAULT = new Policy(new ResourceRule[COUNT], Map.of(), true);
    public static final Policy LOCKDOWN = uniform(ResourceRule.DENY);
    public static final Policy SYSTEM = uniform(ResourceRule.ALLOW);

    /** ROM apps need framework discovery/settings at boot; Android permissions still apply. */
    public static Policy systemAppDefaults(boolean platformSigned) {
        return LOCKDOWN.with(Resource.PACKAGES, ResourceRule.ALLOW)
                .with(Resource.DEBUG_SETTINGS, ResourceRule.ALLOW)
                .with(Resource.NETWORK, ResourceRule.ALLOW)
                .with(Resource.CLIPBOARD, platformSigned ? ResourceRule.ALLOW : ResourceRule.DENY)
                // A public development fixture must not make boot depend on the experimental LSM.
                .with(Resource.NATIVE_FILE_PROBE, ResourceRule.ASK);
    }

    private static Policy uniform(ResourceRule rule) {
        ResourceRule[] arr = new ResourceRule[COUNT];
        Arrays.fill(arr, rule);
        return new Policy(arr, Map.of(), true);
    }

    ResourceRule rawRule(int ordinal) { return rulesByOrdinal[ordinal]; }

    ResourceRule ruleByOrdinal(int ordinal) {
        ResourceRule r = rulesByOrdinal[ordinal];
        return r != null ? r : ResourceRule.ASK;
    }

    boolean hasExplicitRules() { return hasExplicitRules; }

    public boolean hasExplicitRule(Resource resource, Operation operation) {
        return rulesByOrdinal[ResourceAccess.ordinalOf(resource, operation)] != null;
    }

    ResourceRule[] cloneRawRules() { return rulesByOrdinal.clone(); }

    public ResourceRule rule(Resource resource, Operation operation) {
        ResourceRule r = rulesByOrdinal[ResourceAccess.ordinalOf(resource, operation)];
        return r != null ? r : ResourceRule.ASK;
    }

    public ResourceRule rule(ResourceAccess access) {
        Objects.requireNonNull(access);
        ResourceRule r = rulesByOrdinal[access.ordinal()];
        return r != null ? r : ResourceRule.ASK;
    }

    public ResourceRule rule(Resource resource) {
        Objects.requireNonNull(resource);
        int r = resource.ordinal();
        return ResourceRule.restrictRange(
                rulesByOrdinal, ResourceAccess.RESOURCE_START[r], ResourceAccess.RESOURCE_END[r]);
    }

    public Policy with(Resource resource, ResourceRule rule) {
        Objects.requireNonNull(resource);
        Objects.requireNonNull(rule);
        int start = ResourceAccess.RESOURCE_START[resource.ordinal()];
        int end = ResourceAccess.RESOURCE_END[resource.ordinal()];
        for (int ord = start; ord < end; ord++) {
            validateEntry(ResourceAccess.ALL[ord], rule);
        }
        ResourceRule[] copy = rulesByOrdinal.clone();
        for (int ord = start; ord < end; ord++) {
            copy[ord] = rule;
        }
        Map<String, String> scene = (rule.action() == ResourceRule.Action.MOCK
                && !rule.mock().isEmpty() && MockEnvironment.supports(resource))
                ? MockEnvironment.mergeRuleFields(sceneFields, copy) : sceneFields;
        return new Policy(copy, scene, true);
    }

    public Policy with(ResourceAccess access, ResourceRule rule) {
        Objects.requireNonNull(access);
        Objects.requireNonNull(rule);
        validateEntry(access, rule);
        ResourceRule[] copy = rulesByOrdinal.clone();
        copy[access.ordinal()] = rule;
        Map<String, String> scene = (rule.action() == ResourceRule.Action.MOCK
                && !rule.mock().isEmpty() && MockEnvironment.supports(access.resource()))
                ? MockEnvironment.mergeRuleFields(sceneFields, copy) : sceneFields;
        return new Policy(copy, scene, true);
    }

    public Policy with(Resource resource, Operation operation, ResourceRule rule) {
        return with(ResourceAccess.of(resource, operation), rule);
    }

    /** ASK selects the ROM default; explicit restrictions remain authoritative per operation. */
    public Policy withDefaults(Policy defaults) {
        Objects.requireNonNull(defaults);
        ResourceRule[] result = new ResourceRule[COUNT];
        boolean addedMockFields = false;
        for (int i = 0; i < COUNT; i++) {
            ResourceRule configured = rulesByOrdinal[i];
            ResourceRule chosen = (configured == null || configured.action() == ResourceRule.Action.ASK)
                    ? defaults.ruleByOrdinal(i) : configured;
            result[i] = chosen;
            if (chosen != configured
                    && chosen.action() == ResourceRule.Action.MOCK
                    && !chosen.mock().isEmpty()
                    && MockEnvironment.supports(ResourceAccess.ALL[i].resource())) {
                addedMockFields = true;
            }
        }
        Map<String, String> scene = addedMockFields
                ? MockEnvironment.mergeRuleFields(sceneFields, result) : sceneFields;
        return new Policy(result, scene, true);
    }

    public Policy restrict(Policy other) {
        Objects.requireNonNull(other);
        ResourceRule[] result = new ResourceRule[COUNT];
        boolean anySceneMockFields = false;
        for (int i = 0; i < COUNT; i++) {
            ResourceRule r = ruleByOrdinal(i).restrict(other.ruleByOrdinal(i));
            result[i] = r;
            if (r.action() == ResourceRule.Action.MOCK && !r.mock().isEmpty()
                    && MockEnvironment.supports(ResourceAccess.ALL[i].resource())) {
                anySceneMockFields = true;
            }
        }
        if (sceneFields.isEmpty() && other.sceneFields.isEmpty()) {
            Map<String, String> scene = anySceneMockFields
                    ? MockEnvironment.mergeRuleFields(Map.of(), result) : Map.of();
            return new Policy(result, scene, true);
        }
        Map<String, String> mergedScene = new HashMap<>(sceneFields);
        boolean conflict = false;
        for (var field : other.sceneFields.entrySet()) {
            String previous = mergedScene.putIfAbsent(field.getKey(), field.getValue());
            if (previous != null && !previous.equals(field.getValue())) conflict = true;
        }
        // A newly shared UID must not select one member's conflicting scene arbitrarily.
        // Restrict affected grants until the manager explicitly configures the shared boundary.
        if (conflict) {
            for (int i = 0; i < COUNT; i++) {
                if (MockEnvironment.supports(ResourceAccess.ALL[i].resource())) {
                    result[i] = ResourceRule.DENY;
                }
            }
            return new Policy(result, Map.of(), true);
        }
        Map<String, String> scene = MockEnvironment.mergeRuleFields(mergedScene, result);
        return new Policy(result, scene, true);
    }

    /** Order-independent, permutation-invariant policy restriction across all shared-UID members. */
    public static Policy restrictAll(Collection<Policy> policies) {
        if (policies == null || policies.isEmpty()) return SYSTEM;
        if (policies.size() == 1) return Objects.requireNonNull(policies.iterator().next());
        Policy[] arr = new Policy[policies.size()];
        boolean allScenesEmpty = true;
        int idx = 0;
        for (Policy p : policies) {
            Objects.requireNonNull(p);
            arr[idx++] = p;
            if (!p.sceneFields.isEmpty()) allScenesEmpty = false;
        }
        ResourceRule[] result = new ResourceRule[COUNT];
        boolean anySceneMockFields = false;
        for (int i = 0; i < COUNT; i++) {
            ResourceRule r = ResourceRule.restrictAtOrdinal(arr, i);
            result[i] = r;
            if (r.action() == ResourceRule.Action.MOCK && !r.mock().isEmpty()
                    && MockEnvironment.supports(ResourceAccess.ALL[i].resource())) {
                anySceneMockFields = true;
            }
        }
        if (allScenesEmpty) {
            Map<String, String> scene = anySceneMockFields
                    ? MockEnvironment.mergeRuleFields(Map.of(), result) : Map.of();
            return new Policy(result, scene, true);
        }
        Map<String, String> mergedScene = new HashMap<>();
        boolean conflict = false;
        for (Policy p : arr) {
            for (var field : p.sceneFields.entrySet()) {
                String previous = mergedScene.putIfAbsent(field.getKey(), field.getValue());
                if (previous != null && !previous.equals(field.getValue())) conflict = true;
            }
        }
        if (conflict) {
            for (int i = 0; i < COUNT; i++) {
                if (MockEnvironment.supports(ResourceAccess.ALL[i].resource())) {
                    result[i] = ResourceRule.DENY;
                }
            }
            return new Policy(result, Map.of(), true);
        }
        Map<String, String> scene = MockEnvironment.mergeRuleFields(mergedScene, result);
        return new Policy(result, scene, true);
    }

    /** An incomplete historical ceiling restricts only the operations it actually describes. */
    public Policy restrictConfigured(Policy ceiling) {
        Objects.requireNonNull(ceiling);
        if (!ceiling.hasExplicitRules) return this;
        ResourceRule[] copy = null;
        boolean addedMockFields = false;
        for (int i = 0; i < COUNT; i++) {
            ResourceRule ceil = ceiling.rulesByOrdinal[i];
            if (ceil == null) continue;
            ResourceRule restricted = ruleByOrdinal(i).restrict(ceil);
            if (copy == null) copy = rulesByOrdinal.clone();
            copy[i] = restricted;
            if (restricted.action() == ResourceRule.Action.MOCK
                    && !restricted.mock().isEmpty()
                    && MockEnvironment.supports(ResourceAccess.ALL[i].resource())) {
                addedMockFields = true;
            }
        }
        if (copy == null) return this;
        Map<String, String> scene = addedMockFields
                ? MockEnvironment.mergeRuleFields(sceneFields, copy) : sceneFields;
        return new Policy(copy, scene, true);
    }

    public Policy without(Set<ResourceAccess> accesses) {
        Objects.requireNonNull(accesses);
        if (accesses.isEmpty() || !hasExplicitRules) return this;
        ResourceRule[] copy = null;
        for (ResourceAccess access : accesses) {
            if (access == null) continue;
            int ord = access.ordinal();
            if (rulesByOrdinal[ord] != null) {
                if (copy == null) copy = rulesByOrdinal.clone();
                copy[ord] = null;
            }
        }
        return copy == null ? this : new Policy(copy, sceneFields, true);
    }

    public boolean denyNetwork() { return !rule(Resource.NETWORK, Operation.CONNECT).allowsReal(); }
    public boolean denyClipboard() { return !rule(Resource.CLIPBOARD, Operation.READ).allowsReal(); }
    public boolean hideDebugView() { return !rule(Resource.DEBUG_SETTINGS, Operation.READ).allowsReal(); }
    public boolean filterPackages() {
        ResourceRule pkg = rule(Resource.PACKAGES, Operation.DISCOVER);
        return !pkg.allowsReal() || !pkg.scope().isEmpty();
    }
    public Set<String> visiblePackages() { return rule(Resource.PACKAGES, Operation.DISCOVER).scope(); }

    /** Legacy false bits were defaults, not affirmative grants. Scope grants need confirmation. */
    public static Policy legacy(boolean network, boolean clipboard, boolean debug,
            boolean packages, Set<String> packageScope, boolean contacts, Set<String> contactScope,
            boolean documents, Set<String> documentScope) {
        ResourceRule[] arr = new ResourceRule[COUNT];
        for (Resource resource : LEGACY_RESOURCES) {
            for (Operation op : resource.legacyV2Operations()) {
                arr[ResourceAccess.ordinalOf(resource, op)] = ResourceRule.ALLOW;
            }
        }
        Policy result = new Policy(arr, Map.of(), true);
        if (network) result = result.with(Resource.NETWORK, ResourceRule.DENY);
        if (clipboard) result = result.with(Resource.CLIPBOARD, ResourceRule.DENY);
        if (debug) result = result.with(Resource.DEBUG_SETTINGS, ResourceRule.MOCK);
        if (packages) result = result.with(Resource.PACKAGES, legacyScope(packageScope));
        if (contacts) result = result.with(Resource.CONTACTS, legacyScope(contactScope));
        if (documents) result = result.with(Resource.FILES, legacyScope(documentScope));
        return result;
    }

    private static ResourceRule legacyScope(Set<String> scope) {
        return scope.isEmpty() ? ResourceRule.DENY : new ResourceRule(ResourceRule.Action.ALLOW,
                ResourceRule.Lifetime.ALWAYS, scope, Map.of());
    }
}
