// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.*;
import java.util.concurrent.ConcurrentHashMap;

/** Metadata only. Never accepts file contents, location coordinates or network payloads. */
public final class AccessAudit {
    public record Key(int uid, String subject, Resource resource, String operation, long version,
            ResourceRule.Action result, String point) { }
    public record Event(Key key, long first, long last, long count) { }
    private static final long AGE_MS = 7L * 24 * 60 * 60 * 1000;
    public static final int MAX_NON_ALLOW_EVENTS = 10000;
    public static final int MAX_ALLOW_EVENTS = 512;
    private static final int MAX_PENDING_ALLOW_KEYS = 4096;

    private static final class AllowBucket {
        long count;
        long first;
        long last;
        boolean sealed;
        AllowBucket(long now) {
            this.first = now;
            this.last = now;
        }
    }

    private long nextPrune;
    private final LinkedHashMap<Key, Event> nonAllowEvents = new LinkedHashMap<>();
    private final LinkedHashMap<Key, Event> allowEvents = new LinkedHashMap<>();
    private final ConcurrentHashMap<Key, AllowBucket> pendingAllow = new ConcurrentHashMap<>();
    private volatile long committedSequence;
    private volatile long nonAllowSequence;

    /**
     * Records an audit event. DENY, MOCK, and ASK events are recorded immediately and losslessly
     * into the dedicated non-ALLOW ledger (never evicted by ALLOW traffic). High-frequency ALLOW
     * events are coalesced lock-free per key and merged into a bounded recency ring on flush/query.
     */
    public void record(Key key, long now) {
        if (key.result() == ResourceRule.Action.ALLOW) {
            recordAllow(key, now);
            return;
        }
        recordImmediate(key, now);
    }

    /**
     * Merges a coalesced batch of events for a single key (e.g. flushed from a background audit
     * dispatcher) while preserving exact counts, timestamp bounds, and separate ALLOW vs.
     * non-ALLOW retention limits.
     */
    public synchronized void recordBatch(Key key, long first, long last, long count) {
        if (key == null || count <= 0) {
            return;
        }
        final long effectiveFirst = Math.min(first, last);
        final long effectiveLast = Math.max(first, last);
        prune(effectiveLast);
        if (key.result() == ResourceRule.Action.ALLOW) {
            Event previous = allowEvents.remove(key);
            long mergedFirst = previous == null ? effectiveFirst : Math.min(previous.first, effectiveFirst);
            long mergedLast = previous == null ? effectiveLast : Math.max(previous.last, effectiveLast);
            long mergedCount = previous == null ? count : previous.count + count;
            allowEvents.put(key, new Event(key, mergedFirst, mergedLast, mergedCount));
            while (allowEvents.size() > MAX_ALLOW_EVENTS) {
                allowEvents.remove(allowEvents.keySet().iterator().next());
            }
            committedSequence++;
            return;
        }
        Event previous = nonAllowEvents.remove(key);
        long mergedFirst = previous == null ? effectiveFirst : Math.min(previous.first, effectiveFirst);
        long mergedLast = previous == null ? effectiveLast : Math.max(previous.last, effectiveLast);
        long mergedCount = previous == null ? count : previous.count + count;
        nonAllowEvents.put(key, new Event(key, mergedFirst, mergedLast, mergedCount));
        while (nonAllowEvents.size() > MAX_NON_ALLOW_EVENTS) {
            nonAllowEvents.remove(nonAllowEvents.keySet().iterator().next());
        }
        committedSequence++;
        nonAllowSequence++;
    }

    private synchronized void recordImmediate(Key key, long now) {
        prune(now);
        Event previous = nonAllowEvents.remove(key);
        nonAllowEvents.put(key, new Event(key, previous == null ? now : previous.first, now,
                previous == null ? 1 : previous.count + 1));
        while (nonAllowEvents.size() > MAX_NON_ALLOW_EVENTS) {
            nonAllowEvents.remove(nonAllowEvents.keySet().iterator().next());
        }
        committedSequence++;
        nonAllowSequence++;
    }

    private void recordAllow(Key key, long now) {
        if (pendingAllow.size() >= MAX_PENDING_ALLOW_KEYS) {
            flushPendingAllow(now);
        }
        for (;;) {
            AllowBucket bucket = pendingAllow.get(key);
            if (bucket == null) {
                AllowBucket fresh = new AllowBucket(now);
                AllowBucket existing = pendingAllow.putIfAbsent(key, fresh);
                bucket = existing != null ? existing : fresh;
            }
            synchronized (bucket) {
                if (!bucket.sealed) {
                    bucket.count++;
                    if (now < bucket.first) bucket.first = now;
                    if (now > bucket.last) bucket.last = now;
                    return;
                }
            }
            pendingAllow.remove(key, bucket);
        }
    }

    /** Merges all pending coalesced ALLOW counters into the bounded ALLOW ring. */
    public synchronized boolean flushPendingAllow(long now) {
        if (pendingAllow.isEmpty()) return false;
        boolean merged = false;
        prune(now);
        for (var it = pendingAllow.entrySet().iterator(); it.hasNext(); ) {
            var entry = it.next();
            Key key = entry.getKey();
            AllowBucket bucket = entry.getValue();
            final long count, first, last;
            synchronized (bucket) {
                if (bucket.sealed) {
                    pendingAllow.remove(key, bucket);
                    continue;
                }
                bucket.sealed = true;
                count = bucket.count;
                first = bucket.first;
                last = bucket.last;
            }
            pendingAllow.remove(key, bucket);
            if (count <= 0) continue;
            Event previous = allowEvents.remove(key);
            long mergedFirst = previous == null ? first : Math.min(previous.first, first);
            long mergedLast = previous == null ? last : Math.max(previous.last, last);
            long mergedCount = previous == null ? count : previous.count + count;
            allowEvents.put(key, new Event(key, mergedFirst, mergedLast, mergedCount));
            while (allowEvents.size() > MAX_ALLOW_EVENTS) {
                allowEvents.remove(allowEvents.keySet().iterator().next());
            }
            merged = true;
        }
        if (merged) committedSequence++;
        return merged;
    }

    public boolean hasPendingAllow() { return !pendingAllow.isEmpty(); }
    public int pendingAllowKeyCount() { return pendingAllow.size(); }
    public long committedSequence() { return committedSequence; }
    public long nonAllowSequence() { return nonAllowSequence; }
    public synchronized int eventCount() { return nonAllowEvents.size() + allowEvents.size(); }
    public synchronized int allowEventCount() { return allowEvents.size(); }
    public synchronized int nonAllowEventCount() { return nonAllowEvents.size(); }

    private void prune(long now) {
        if (now < nextPrune) return;
        nonAllowEvents.values().removeIf(e -> now - e.last > AGE_MS);
        allowEvents.values().removeIf(e -> now - e.last > AGE_MS);
        nextPrune = now + 60000;
    }

    /**
     * Restores persisted audit rows, preserving 100% of valid DENY/MOCK/ASK rows (up to
     * {@link #MAX_NON_ALLOW_EVENTS}) while compacting historical ALLOW rows down to the
     * {@link #MAX_ALLOW_EVENTS} most recent entries by {@code last} timestamp.
     */
    public synchronized void restore(List<Event> saved, long now) {
        pendingAllow.clear();
        nonAllowEvents.clear();
        allowEvents.clear();
        List<Event> validAllow = new ArrayList<>();
        for (Event event : saved) {
            if (event.count > 0 && event.last >= event.first && event.last <= now
                    && now - event.last <= AGE_MS) {
                if (event.key.result() == ResourceRule.Action.ALLOW) {
                    validAllow.add(event);
                } else {
                    nonAllowEvents.remove(event.key);
                    nonAllowEvents.put(event.key, event);
                    while (nonAllowEvents.size() > MAX_NON_ALLOW_EVENTS) {
                        nonAllowEvents.remove(nonAllowEvents.keySet().iterator().next());
                    }
                }
            }
        }
        if (validAllow.size() > MAX_ALLOW_EVENTS) {
            validAllow.sort(Comparator.comparingLong(Event::last));
            validAllow = validAllow.subList(validAllow.size() - MAX_ALLOW_EVENTS, validAllow.size());
        }
        for (Event event : validAllow) {
            allowEvents.remove(event.key);
            allowEvents.put(event.key, event);
            while (allowEvents.size() > MAX_ALLOW_EVENTS) {
                allowEvents.remove(allowEvents.keySet().iterator().next());
            }
        }
        committedSequence++;
        nonAllowSequence++;
    }

    public synchronized List<Event> snapshot(long now) {
        flushPendingAllow(now);
        prune(now);
        List<Event> combined = new ArrayList<>(nonAllowEvents.size() + allowEvents.size());
        combined.addAll(nonAllowEvents.values());
        combined.addAll(allowEvents.values());
        return List.copyOf(combined);
    }
}
