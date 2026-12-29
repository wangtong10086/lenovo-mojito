/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "lid_debounce.h"

#include <cassert>
#include <cstdio>

namespace {

constexpr int64_t kMs = 1'000'000LL;

void testInitialStatesImmediate() {
    mojito::LidDebounce d_open;
    auto e0 = d_open.onHallSample(0, 10 * kMs);
    assert(e0.has_value() && *e0 == 0);
    assert(!d_open.hasPendingClose());
    assert(d_open.pollTimeoutMs(10 * kMs) == -1);

    mojito::LidDebounce d_closed;
    auto e1 = d_closed.onHallSample(1, 10 * kMs);
    assert(e1.has_value() && *e1 == 1);
    assert(!d_closed.hasPendingClose());
    assert(d_closed.pollTimeoutMs(10 * kMs) == -1);
}

void testNormalCloseAndImmediateOpenWake() {
    mojito::LidDebounce d;
    assert(d.onHallSample(0, 100 * kMs) == std::optional<int>(0));

    // Lid closes at t=1000 ms -> debounced for 150 ms
    assert(!d.onHallSample(1, 1000 * kMs).has_value());
    assert(d.hasPendingClose());
    assert(d.pollTimeoutMs(1000 * kMs) == 150);

    // At t=1149 ms: still waiting (1 ms remaining)
    assert(!d.onPollTick(1149 * kMs).has_value());
    assert(d.pollTimeoutMs(1149 * kMs) == 1);

    // At t=1150 ms: emits SW_LID=1
    assert(d.onPollTick(1150 * kMs) == std::optional<int>(1));
    assert(!d.hasPendingClose());
    assert(d.pollTimeoutMs(1150 * kMs) == -1);

    // Duplicate close sample is a no-op
    assert(!d.onHallSample(1, 1200 * kMs).has_value());
    assert(!d.hasPendingClose());

    // Lid opens at t=5000 ms -> emits SW_LID=0 IMMEDIATELY (0 ms wake latency)
    assert(d.onHallSample(0, 5000 * kMs) == std::optional<int>(0));
    assert(!d.hasPendingClose());
    assert(d.pollTimeoutMs(5000 * kMs) == -1);
}

void testOpenCloseBounceCancelled() {
    // Reproduces live 97 ms Hall bounce observed on TB522FU (00:57:57.092 -> 00:57:57.189)
    mojito::LidDebounce d;
    assert(d.onHallSample(1, 100 * kMs) == std::optional<int>(1));  // boot closed

    // Open at t=1000 ms -> immediate wake
    assert(d.onHallSample(0, 1000 * kMs) == std::optional<int>(0));

    // Spurious close bounce 97 ms later -> armed, NOT emitted
    assert(!d.onHallSample(1, 1097 * kMs).has_value());
    assert(d.hasPendingClose());
    assert(d.pollTimeoutMs(1097 * kMs) == 150);

    // Hall settles back to open 33 ms later -> pending close cancelled, no redundant open emit
    assert(!d.onHallSample(0, 1130 * kMs).has_value());
    assert(!d.hasPendingClose());
    assert(d.pollTimeoutMs(1130 * kMs) == -1);
    assert(!d.onPollTick(1300 * kMs).has_value());
    assert(d.emittedState() == 0);
}

void testCloseBounceResetsDeadlineAndSettles() {
    mojito::LidDebounce d;
    assert(d.onHallSample(0, 0) == std::optional<int>(0));

    // Close -> bounce open at 40 ms -> close again at 70 ms
    assert(!d.onHallSample(1, 1000 * kMs).has_value());
    assert(!d.onHallSample(0, 1040 * kMs).has_value());
    assert(!d.hasPendingClose());

    assert(!d.onHallSample(1, 1070 * kMs).has_value());
    assert(d.hasPendingClose());
    // Repeated close sample at 1100 ms must NOT push deadline out past 1220 ms
    assert(!d.onHallSample(1, 1100 * kMs).has_value());
    assert(d.pollTimeoutMs(1100 * kMs) == 120);

    assert(!d.onPollTick(1219 * kMs).has_value());
    assert(d.onPollTick(1220 * kMs) == std::optional<int>(1));
    assert(d.emittedState() == 1);
}

void testSubMillisecondRoundingNeverBusySpins() {
    mojito::LidDebounce d;
    assert(d.onHallSample(0, 0) == std::optional<int>(0));
    assert(!d.onHallSample(1, 1000 * kMs).has_value());
    // 0.2 ms remaining -> rounds up to 1 ms
    assert(d.pollTimeoutMs(1150 * kMs - 200'000LL) == 1);
    // Exact deadline -> 0 ms
    assert(d.pollTimeoutMs(1150 * kMs) == 0);
}

}  // namespace

int main() {
    testInitialStatesImmediate();
    testNormalCloseAndImmediateOpenWake();
    testOpenCloseBounceCancelled();
    testCloseBounceResetsDeadlineAndSettles();
    testSubMillisecondRoundingNeverBusySpins();
    std::puts("lid_debounce_test: ALL 5 TESTS PASSED");
    return 0;
}
