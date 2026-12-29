// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace KWin
{
// Per keyboard grab. The serial in zwp_input_method_context_v1.key is
// a text-input state serial, not the outgoing wl_keyboard.key serial.
// Match the timestamp sent to the IM, scan code and edge in delivery order.
class InputMethodKeys
{
public:
    using Clock = std::chrono::steady_clock;
    struct Modifiers {
        uint32_t depressed, latched, locked, group;
        bool operator==(const Modifiers &) const = default;
    };
    struct Snapshot {
        uint32_t time;
        Modifiers mods;
        bool operator==(const Snapshot &) const = default;
    };

    void clear()
    {
        m_events = {};
        m_head = m_count = 0;
    }

    void setGroup(uint32_t group)
    {
        if (m_group != group) {
            clear();
            m_group = group;
        }
    }

    uint32_t remember(uint32_t time, uint32_t key, bool pressed, Modifiers mods, Clock::time_point now = Clock::now())
    {
        setGroup(mods.group);
        expire(now);
        if (m_count == m_events.size()) {
            discard();
        }
        // Several edges can share a millisecond when KWin drains a queue.
        // Break ties only on the IM wire, without delaying input. Preserve
        // ordering over uint32 wrap and give clients the original time.
        uint32_t wire = time;
        if (m_count) {
            const uint32_t last = at(m_count - 1).wire;
            if (last - time <= maxLead) {
                wire = last;
                for (size_t i = m_count; i && wire - time < maxLead; --i) {
                    const auto &prev = at(i - 1);
                    if (prev.wire != wire) {
                        break;
                    }
                    if (prev.key == key && prev.pressed == pressed) {
                        ++wire;
                        break;
                    }
                }
            }
        }
        m_events[(m_head + m_count) % m_events.size()] = {now, wire, key, pressed, {time, mods}};
        ++m_count;
        return wire;
    }

    std::optional<Snapshot> take(uint32_t wire, uint32_t key, bool pressed, Clock::time_point now = Clock::now())
    {
        expire(now);
        std::optional<Snapshot> result;
        size_t consumed = 0;
        for (size_t i = 0; i < m_count; ++i) {
            const auto &e = at(i);
            if (e.wire != wire || e.key != key || e.pressed != pressed) {
                continue;
            }
            if (result && *result != e.snapshot) {
                // A saturated or out-of-order source is ambiguous. Keep
                // upstream handling and discard unmatched history.
                clear();
                return std::nullopt;
            }
            if (!result) {
                result = e.snapshot;
                consumed = i + 1;
            }
        }
        // Any older unreturned keys were consumed by the input method.
        // An unrelated synthetic event cannot drain later physical input.
        for (size_t i = 0; i < consumed; ++i) {
            discard();
        }
        return result;
    }

private:
    void discard()
    {
        m_events[m_head] = {};
        m_head = (m_head + 1) % m_events.size();
        --m_count;
    }
    void expire(Clock::time_point now)
    {
        // A cold IM can forward a whole chord after more than one second.
        // Use the default KWin client ping timeout as a hard age bound.
        // Matching still requires the same grab, focus, layout and key.
        while (m_count && now - m_events[m_head].arrival >= std::chrono::seconds(5)) {
            discard();
        }
    }
    struct Event {
        Clock::time_point arrival;
        uint32_t wire, key;
        bool pressed;
        Snapshot snapshot;
    };
    const Event &at(size_t index) const
    {
        return m_events[(m_head + index) % m_events.size()];
    }
    static constexpr uint32_t maxLead = 8;
    std::array<Event, 64> m_events{};
    uint32_t m_group = 0;
    size_t m_head = 0;
    size_t m_count = 0;
};
} // namespace KWin
