// SPDX-License-Identifier: LGPL-2.1-or-later
#include "inputmethodkeys_p.h"

#include <cassert>
#include <cstdio>
#include <limits>

using namespace std::chrono_literals;
using History = KWin::InputMethodKeys;
using Snapshot = History::Snapshot;
constexpr History::Modifiers plain{0, 0, 0, 0};
constexpr History::Modifiers ctrl{4, 0, 0, 0};
constexpr History::Modifiers shift{1, 0, 0, 0};
constexpr History::Modifiers latched{128, 8, 2, 0};
constexpr History::Modifiers second{0, 0, 0, 1};

int main()
{
    History queue;
    const auto t = History::Clock::time_point{};
    // A whole shortcut can arrive before the input method replies.
    queue.remember(0, 29, true, ctrl, t);
    queue.remember(0, 31, true, ctrl, t);
    queue.remember(0, 31, false, ctrl, t);
    queue.remember(0, 29, false, plain, t);
    assert(!queue.take(1, 29, true, t));
    assert(!queue.take(0, 30, true, t));
    assert(queue.take(0, 29, true, t) == (Snapshot{0, ctrl}));
    assert(queue.take(0, 31, true, t) == (Snapshot{0, ctrl}));
    assert(queue.take(0, 31, false, t) == (Snapshot{0, ctrl}));
    assert(queue.take(0, 29, false, t) == (Snapshot{0, plain}));
    assert(!queue.take(0, 29, false, t));
    // Composition consumed the first two keys. Retire them on a later match.
    queue.remember(2, 1, true, shift, t);
    queue.remember(2, 1, false, shift, t);
    queue.remember(3, 2, true, latched, t);
    assert(queue.take(3, 2, true, t) == (Snapshot{3, latched}));
    assert(!queue.take(2, 1, true, t));
    // An earlier plain key must not acquire a later Ctrl. Check clock wrap,
    // equal timestamps, different edges and scan codes.
    constexpr auto last = std::numeric_limits<uint32_t>::max();
    queue.remember(last, 16, true, plain, t);
    queue.remember(0, 16, false, ctrl, t);
    assert(queue.take(last, 16, true, t + 999ms) == (Snapshot{last, plain}));
    assert(queue.take(0, 16, false, t + 999ms) == (Snapshot{0, ctrl}));
    // The IM consumed a word and then returned the save chord after a
    // dictionary stall. The live Ctrl state has already been released.
    queue.remember(60337, 57, true, plain, t);
    queue.remember(60338, 29, true, ctrl, t);
    queue.remember(60338, 31, true, ctrl, t);
    queue.remember(60339, 31, false, ctrl, t);
    queue.remember(60339, 29, false, plain, t);
    assert(queue.take(60338, 29, true, t + 1780ms) == (Snapshot{60338, ctrl}));
    assert(queue.take(60338, 31, true, t + 1780ms) == (Snapshot{60338, ctrl}));
    assert(queue.take(60339, 31, false, t + 1780ms) == (Snapshot{60339, ctrl}));
    assert(queue.take(60339, 29, false, t + 4999ms) == (Snapshot{60339, plain}));
    assert(!queue.take(60337, 57, true, t + 4999ms));
    // A stale event or one preceding a focus or layout change cannot match.
    queue.remember(8, 31, true, ctrl, t);
    assert(!queue.take(8, 31, true, t + 5s));
    queue.remember(9, 31, true, ctrl, t);
    queue.clear();
    assert(!queue.take(9, 31, true, t));
    queue.remember(10, 31, true, ctrl, t);
    queue.setGroup(1);
    queue.setGroup(0);
    assert(!queue.take(10, 31, true, t));
    queue.remember(11, 31, true, ctrl, t);
    queue.remember(12, 31, false, second, t);
    assert(!queue.take(11, 31, true, t));
    assert(queue.take(12, 31, false, t) == (Snapshot{12, second}));
    // A single input packet batch can include shifted and unshifted
    // instances of the same key. Preserve the original client timestamp.
    for (uint32_t start : {13u, last - 1u, last}) {
        for (unsigned i = 0; i < 4; ++i) {
            const auto mods = (i == 0 || i == 3) ? shift : plain;
            assert(queue.remember(start, 20, true, mods, t) == start + i);
            assert(queue.remember(start, 20, false, mods, t) == start + i);
        }
        assert(queue.remember(start + 1, 31, true, ctrl, t) == start + 3);
        for (unsigned i = 0; i < 4; ++i) {
            Snapshot expected{start, (i == 0 || i == 3) ? shift : plain};
            assert(queue.take(start + i, 20, true, t) == expected);
            assert(queue.take(start + i, 20, false, t) == expected);
        }
        assert(queue.take(start + 3, 31, true, t) == (Snapshot{start + 1, ctrl}));
    }
    // No match for a consumed key after the IM forwards the second one.
    assert(queue.remember(40, 31, true, ctrl, t) == 40);
    assert(queue.remember(40, 31, true, plain, t) == 41);
    assert(queue.take(41, 31, true, t) == (Snapshot{40, plain}));
    assert(!queue.take(40, 31, true, t));
    // Fail closed if collisions exceed the wire adjustment bound.
    for (unsigned i = 0; i < 10; ++i) {
        assert(queue.remember(50, 31, true, i % 2 ? ctrl : plain, t) <= 58);
    }
    assert(!queue.take(58, 31, true, t));
    assert(!queue.take(58, 31, true, t));
    // Many consumed keys never grow the queue. Check both sides of the cap.
    for (unsigned i = 0; i < 8192; ++i) {
        queue.remember(i, 31, true, i % 2 ? ctrl : plain, t);
    }
    assert(!queue.take(8127, 31, true, t));
    for (unsigned i = 8128; i < 8192; ++i) {
        assert(queue.take(i, 31, true, t) == (Snapshot{i, i % 2 ? ctrl : plain}));
    }
    std::printf("PASS input method modifier history, %zu bytes per grab\n", sizeof(queue));
}
