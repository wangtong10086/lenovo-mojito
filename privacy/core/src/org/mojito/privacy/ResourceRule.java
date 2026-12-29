// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.*;

/** Empty scope means unrestricted; scopes apply only to the selected resource. */
public record ResourceRule(Action action, Lifetime lifetime, Set<String> scope,
        Map<String,String> mock) {
    public enum Action { ASK, ALLOW, DENY, MOCK }
    public enum Lifetime { SESSION, FOREGROUND, ALWAYS }
    public static final ResourceRule ASK = new ResourceRule(Action.ASK, Lifetime.ALWAYS, Set.of(), Map.of());
    public static final ResourceRule DENY = new ResourceRule(Action.DENY, Lifetime.ALWAYS, Set.of(), Map.of());
    public static final ResourceRule ALLOW = new ResourceRule(Action.ALLOW, Lifetime.ALWAYS, Set.of(), Map.of());
    public static final ResourceRule MOCK = new ResourceRule(Action.MOCK, Lifetime.ALWAYS, Set.of(), Map.of());

    public static ResourceRule of(Action action) {
        return switch (Objects.requireNonNull(action)) {
            case ASK -> ASK;
            case ALLOW -> ALLOW;
            case DENY -> DENY;
            case MOCK -> MOCK;
        };
    }
    public ResourceRule {
        Objects.requireNonNull(action); Objects.requireNonNull(lifetime);
        scope = Set.copyOf(scope); mock = Map.copyOf(mock);
        if (scope.size() > 4096 || mock.size() > 64) throw new IllegalArgumentException("Rule too large");
        for (String item : scope) if (item.isEmpty() || item.length() > 4096)
            throw new IllegalArgumentException("Invalid scope");
        for (var item : mock.entrySet()) if (item.getKey().isEmpty()
                || item.getKey().length() > 128 || item.getValue().length() > 16000)
            throw new IllegalArgumentException("Invalid mock field");
        if (action != Action.MOCK && !mock.isEmpty()) throw new IllegalArgumentException("Mock fields without Mock");
        if ((action == Action.ASK || action == Action.DENY)
                && (lifetime != Lifetime.ALWAYS || !scope.isEmpty()))
            throw new IllegalArgumentException("Inactive grant has scope or lifetime");
    }
    public boolean allowsReal() { return action == Action.ALLOW; }

    /** Shared UID members cannot broaden one another's grants. */
    public ResourceRule restrict(ResourceRule other) {
        if (this == other) return this;
        if (action == Action.DENY || other.action == Action.DENY) return DENY;
        if (action == Action.ASK || other.action == Action.ASK) return ASK;
        if (action == Action.MOCK && other.action == Action.MOCK && !mock.equals(other.mock)) return DENY;
        if (this.equals(other)) return this;
        Set<String> objects;
        if (scope.isEmpty()) {
            objects = other.scope;
        } else if (other.scope.isEmpty() || scope.equals(other.scope)) {
            objects = scope;
        } else {
            Set<String> smaller = scope.size() <= other.scope.size() ? scope : other.scope;
            Set<String> larger = smaller == scope ? other.scope : scope;
            HashSet<String> inter = null;
            for (String item : smaller) {
                if (larger.contains(item)) {
                    if (inter == null) inter = new HashSet<>(smaller.size());
                    inter.add(item);
                }
            }
            if (inter == null) return DENY;
            objects = inter;
        }
        Lifetime duration = lifetime.ordinal() < other.lifetime.ordinal() ? lifetime : other.lifetime;
        boolean synthetic = action == Action.MOCK || other.action == Action.MOCK;
        Action resultAction = synthetic ? Action.MOCK : Action.ALLOW;
        Map<String, String> resultMock = action == Action.MOCK ? mock : other.mock;
        if (duration == Lifetime.ALWAYS && objects.isEmpty() && resultMock.isEmpty()) {
            return synthetic ? MOCK : ALLOW;
        }
        if (resultAction == action && duration == lifetime && objects == scope && resultMock == mock) {
            return this;
        }
        if (resultAction == other.action && duration == other.lifetime && objects == other.scope && resultMock == other.mock) {
            return other;
        }
        return new ResourceRule(resultAction, duration, objects, resultMock);
    }

    /**
     * Order-independent, strictly permutation-invariant restriction across all members
     * (e.g. sharedUserId packages or multi-operation resource summaries).
     *
     * <p>Pass 1 checks every member for DENY, pairwise MOCK incompatibility, and
     * scope intersection emptiness before Pass 2 applies ASK, preventing ASK from
     * masking pairwise conflicts between ALLOW/MOCK rules regardless of order.
     */
    public static ResourceRule restrictAll(Collection<ResourceRule> rules) {
        if (rules == null || rules.isEmpty()) return ALLOW;
        if (rules.size() == 1) return Objects.requireNonNull(rules.iterator().next());
        boolean sawAsk = false;
        boolean sawMock = false;
        Map<String, String> mergedMock = null;
        Set<String> firstScope = null;
        HashSet<String> mergedScope = null;
        Lifetime minLifetime = Lifetime.ALWAYS;
        for (ResourceRule r : rules) {
            Objects.requireNonNull(r);
            if (r.action == Action.DENY) return DENY;
            if (r.action == Action.ASK) {
                sawAsk = true;
                continue;
            }
            if (r.action == Action.MOCK) {
                if (!sawMock) {
                    sawMock = true;
                    mergedMock = r.mock;
                } else if (!mergedMock.equals(r.mock)) {
                    return DENY;
                }
            }
            if (!r.scope.isEmpty()) {
                if (mergedScope == null) {
                    if (firstScope == null) {
                        firstScope = r.scope;
                    } else if (!firstScope.equals(r.scope)) {
                        mergedScope = intersectScopes(firstScope, r.scope);
                        if (mergedScope == null) return DENY;
                    }
                } else {
                    mergedScope.retainAll(r.scope);
                    if (mergedScope.isEmpty()) return DENY;
                }
            }
            if (r.lifetime.ordinal() < minLifetime.ordinal()) {
                minLifetime = r.lifetime;
            }
        }
        if (sawAsk) return ASK;
        Set<String> finalScope = mergedScope != null ? mergedScope : (firstScope != null ? firstScope : Set.of());
        Map<String, String> finalMock = sawMock ? mergedMock : Map.of();
        if (minLifetime == Lifetime.ALWAYS && finalScope.isEmpty() && finalMock.isEmpty()) {
            return sawMock ? MOCK : ALLOW;
        }
        return new ResourceRule(
                sawMock ? Action.MOCK : Action.ALLOW,
                minLifetime,
                finalScope,
                finalMock);
    }

    /** Allocation-free V-14 restriction over a contiguous range of rules (null entries mean ASK). */
    static ResourceRule restrictRange(ResourceRule[] rules, int from, int to) {
        int len = to - from;
        if (len <= 0) return ALLOW;
        if (len == 1) {
            ResourceRule only = rules[from];
            return only != null ? only : ASK;
        }
        boolean sawAsk = false;
        boolean sawMock = false;
        Map<String, String> mergedMock = null;
        Set<String> firstScope = null;
        HashSet<String> mergedScope = null;
        Lifetime minLifetime = Lifetime.ALWAYS;
        ResourceRule singleNonAsk = null;
        boolean allEqual = true;
        for (int i = from; i < to; i++) {
            ResourceRule r = rules[i];
            if (r == null) r = ASK;
            if (r.action == Action.DENY) return DENY;
            if (r.action == Action.ASK) {
                sawAsk = true;
                allEqual = false;
                continue;
            }
            if (singleNonAsk == null) {
                singleNonAsk = r;
            } else if (allEqual && singleNonAsk != r && !singleNonAsk.equals(r)) {
                allEqual = false;
            }
            if (r.action == Action.MOCK) {
                if (!sawMock) {
                    sawMock = true;
                    mergedMock = r.mock;
                } else if (!mergedMock.equals(r.mock)) {
                    return DENY;
                }
            }
            if (!r.scope.isEmpty()) {
                if (mergedScope == null) {
                    if (firstScope == null) {
                        firstScope = r.scope;
                    } else if (!firstScope.equals(r.scope)) {
                        mergedScope = intersectScopes(firstScope, r.scope);
                        if (mergedScope == null) return DENY;
                    }
                } else {
                    mergedScope.retainAll(r.scope);
                    if (mergedScope.isEmpty()) return DENY;
                }
            }
            if (r.lifetime.ordinal() < minLifetime.ordinal()) {
                minLifetime = r.lifetime;
            }
        }
        if (sawAsk) return ASK;
        if (allEqual && singleNonAsk != null) return singleNonAsk;
        Set<String> finalScope = mergedScope != null ? mergedScope : (firstScope != null ? firstScope : Set.of());
        Map<String, String> finalMock = sawMock ? mergedMock : Map.of();
        if (minLifetime == Lifetime.ALWAYS && finalScope.isEmpty() && finalMock.isEmpty()) {
            return sawMock ? MOCK : ALLOW;
        }
        return new ResourceRule(
                sawMock ? Action.MOCK : Action.ALLOW,
                minLifetime,
                finalScope,
                finalMock);
    }

    /** Allocation-free V-14 restriction across multiple policies at a single ordinal. */
    static ResourceRule restrictAtOrdinal(Policy[] policies, int ordinal) {
        boolean sawAsk = false;
        boolean sawMock = false;
        Map<String, String> mergedMock = null;
        Set<String> firstScope = null;
        HashSet<String> mergedScope = null;
        Lifetime minLifetime = Lifetime.ALWAYS;
        ResourceRule singleNonAsk = null;
        boolean allEqual = true;
        for (int i = 0; i < policies.length; i++) {
            ResourceRule r = policies[i].rawRule(ordinal);
            if (r == null) r = ASK;
            if (r.action == Action.DENY) return DENY;
            if (r.action == Action.ASK) {
                sawAsk = true;
                allEqual = false;
                continue;
            }
            if (singleNonAsk == null) {
                singleNonAsk = r;
            } else if (allEqual && singleNonAsk != r && !singleNonAsk.equals(r)) {
                allEqual = false;
            }
            if (r.action == Action.MOCK) {
                if (!sawMock) {
                    sawMock = true;
                    mergedMock = r.mock;
                } else if (!mergedMock.equals(r.mock)) {
                    return DENY;
                }
            }
            if (!r.scope.isEmpty()) {
                if (mergedScope == null) {
                    if (firstScope == null) {
                        firstScope = r.scope;
                    } else if (!firstScope.equals(r.scope)) {
                        mergedScope = intersectScopes(firstScope, r.scope);
                        if (mergedScope == null) return DENY;
                    }
                } else {
                    mergedScope.retainAll(r.scope);
                    if (mergedScope.isEmpty()) return DENY;
                }
            }
            if (r.lifetime.ordinal() < minLifetime.ordinal()) {
                minLifetime = r.lifetime;
            }
        }
        if (sawAsk) return ASK;
        if (allEqual && singleNonAsk != null) return singleNonAsk;
        Set<String> finalScope = mergedScope != null ? mergedScope : (firstScope != null ? firstScope : Set.of());
        Map<String, String> finalMock = sawMock ? mergedMock : Map.of();
        if (minLifetime == Lifetime.ALWAYS && finalScope.isEmpty() && finalMock.isEmpty()) {
            return sawMock ? MOCK : ALLOW;
        }
        return new ResourceRule(
                sawMock ? Action.MOCK : Action.ALLOW,
                minLifetime,
                finalScope,
                finalMock);
    }

    private static HashSet<String> intersectScopes(Set<String> a, Set<String> b) {
        Set<String> smaller = a.size() <= b.size() ? a : b;
        Set<String> larger = smaller == a ? b : a;
        HashSet<String> inter = null;
        for (String item : smaller) {
            if (larger.contains(item)) {
                if (inter == null) inter = new HashSet<>(smaller.size());
                inter.add(item);
            }
        }
        return inter;
    }
}
