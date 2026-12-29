// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// SM8750P only. Resource IDs and units come from the sun 6+2 configuration
// in /vendor/etc/perf. Perfd performs arbitration and owns all expiry timers.
enum {
    kCpuGoldMHz = 0x40800000,
    kCpuPrimeMHz = 0x40800200,
    kGpuMHz = 0x4280c000,
    kGpuDefaultLevel = 0x42800000,
    kGpuIdleMs = 0x4282c000,
    kGpuTouchWake = 0x42834000,
    kDdrGoldKHz = 0x43488000,
    kStartMs = 24,
    kMinIntervalMs = 450,
    // Only an incoming foreground signal may renew a bounded CPU vote.
    // Leave room for jitter between 300 ms input messages. If the
    // controller dies, perfd restores the clocks without another event.
    kRenewMinMs = 180,
    kLeaseMs = 560,
    kIdleMs = 9000,
    // Foreground GPU timeout only, in ms. Bound the last refresh from
    // unrelated repaints even if the desktop never sends another event.
    kTailStepMs = 2200,
    kTailSteps = 4,
    kBackground = 0,
    kQuiet,
    kBurst,
};

struct DisplayHint {
    int (*acquire)(int, int, int *, int);
    int (*release)(int);
    int handle;
    int idle[kTailSteps];
    int64_t quiet_ms;
    int64_t last_ms;
    int64_t last_start_ms;
    bool attempted_start;
    int state;
    bool started;
};

// The three cpu.shares values are written by applyLinuxPerfStateLocked.
// The idle and background latency_sensitive flags alone are indistinguishable.
static inline int parse_activity(const char *value, size_t len) {
    if (len && value[len-1] == '\n') --len;
    if (len == 4 && !memcmp(value, "2048", len)) return kBurst;
    if (len == 4 && !memcmp(value, "1536", len)) return kQuiet;
    if (len == 3 && !memcmp(value, "256", len)) return kBackground;
    // Before the first desktop the cgroup can still have its default weight.
    if (len == 4 && !memcmp(value, "1024", len)) return kBackground;
    return -1;
}

static inline void drop_timer(struct DisplayHint *hint, int64_t now_ms) {
    if (hint->handle > 0 && now_ms - hint->last_ms < kLeaseMs)
        hint->release(hint->handle);
    hint->handle = 0;
}

// During a pause even a single unrelated redraw re-arms KGSL with
// the current idle timeout. Let perfd select the largest unexpired
// timeout. Remaining allowances fall from 8.8 s to 2.2 s. Requests
// never contain a frequency floor or a touch wake. The votes last
// at most 8.8 s. Their nominal intervals cannot extend a re-armed
// timer past 11 s from quiet. Other clients and timer jitter may.
static inline int tail_duration(int step) {
    return (kTailSteps-step)*kTailStepMs;
}

static inline void drop_idle(struct DisplayHint *hint, int64_t now_ms) {
    for (int i = 0; i < kTailSteps; ++i) {
        if (hint->idle[i] > 0 && now_ms - hint->quiet_ms < tail_duration(i))
            hint->release(hint->idle[i]);
        hint->idle[i] = 0;
    }
}

static inline bool start_idle(struct DisplayHint *hint, int64_t now_ms) {
    hint->quiet_ms = now_ms;
    for (int i = 0; i < kTailSteps; ++i) {
        int timer[] = { kGpuIdleMs, (i+1)*kTailStepMs };
        int handle = hint->acquire(0, tail_duration(i), timer, 2);
        if (handle <= 0) {
            drop_idle(hint, now_ms);
            return false;
        }
        hint->idle[i] = handle;
    }
    return true;
}

// Only a quiet-to-burst edge may wake the GPU. Writes during sustained
// input refresh the CPU vote, never the startup pulse. No polling.
static inline bool display_activity(struct DisplayHint *hint, int state, int64_t now_ms) {
    const bool entering = hint->state != state;
    const bool pause = state == kQuiet && hint->state == kBurst &&
                       hint->handle > 0 && now_ms - hint->last_ms < kLeaseMs;
    hint->state = state;
    if (state == kBackground && entering) drop_idle(hint, now_ms);
    if (state != kBurst) {
        drop_timer(hint, now_ms);
        return !pause || start_idle(hint, now_ms);
    }
    if (!entering && hint->started && now_ms - hint->last_ms < kRenewMinMs) return true;
    // On the TB522FU the first work after slumber can reset an active
    // 900 MHz floor to level 12 (222 MHz). Use the matching wake level
    // 3 for the same start interval. Perfd restores both without a
    // userspace timer.
    int start[] = { kGpuTouchWake, 1, kCpuGoldMHz, 3456, kCpuPrimeMHz, 3513,
                    kGpuMHz, 900, kGpuDefaultLevel, 3,
                    kDdrGoldKHz, 2736000 };
    bool ok = true;
    if (entering && (!hint->attempted_start || now_ms - hint->last_start_ms >= kMinIntervalMs)) {
        ok = hint->acquire(0, kStartMs, start, sizeof(start)/sizeof(start[0])) > 0;
        hint->last_start_ms = now_ms;
        hint->attempted_start = true;
    }
    int timer[] = { kGpuIdleMs, kIdleMs, kCpuGoldMHz, 2350, kCpuPrimeMHz, 1950 };
    int next = hint->acquire(0, kLeaseMs, timer, sizeof(timer)/sizeof(timer[0]));
    // Submit the latency-sensitive work before cancelling idle votes.
    // Keep the existing allowance in place during the handoff.
    if (entering) drop_idle(hint, now_ms);
    // A rejected refresh does not invalidate the previous timed vote.
    if (next <= 0) return false;
    if (next != hint->handle) drop_timer(hint, now_ms);
    hint->started = true;
    hint->last_ms = now_ms;
    hint->handle = next;
    return ok;
}
