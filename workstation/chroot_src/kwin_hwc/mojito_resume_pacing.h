// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <chrono>

namespace mojito_hwc
{

// Another plane can be acknowledged while the required buffer is still
// busy. A retry to keep the latched planes must share the original deadline.
// Keep enough time for a 30 Hz panel to switch modes. Only the fallback to
// GL is timed here. Buffer references still wait for their release fences.
inline std::chrono::milliseconds directHoldRemaining(std::chrono::nanoseconds elapsed)
{
    using namespace std::chrono_literals;
    if (elapsed < 0ns || elapsed >= 75ms) {
        return 0ms;
    }
    return std::chrono::ceil<std::chrono::milliseconds>(75ms - elapsed);
}

// During an adaptive mode change the shared period can still describe the
// old 60 Hz mode. Only protect the start of an input burst, never the
// presentation feedback, a manual cap, or the external display.
inline int wakeRefresh(int live, int peak, std::chrono::nanoseconds sinceWake)
{
    using namespace std::chrono_literals;
    return sinceWake >= 0ns && sinceWake < 48ms && live <= 65000
        ? std::max(live, peak) : live;
}

// After a static 30 Hz panel wakes, the second Choreographer callback can
// still be three fast periods away. Let KWin produce at most one intervening
// frame. An actual tick always supersedes the estimate. Slot ownership and
// the compositor's release fences are independent of this deadline.
class ResumePacing
{
    using Ns = std::chrono::nanoseconds;

public:
    void pulse(Ns now, Ns previous, Ns input, bool kgsl)
    {
        using namespace std::chrono_literals;
        m_firstPulse = kgsl && previous > 0ns && now - previous >= 300ms
                && input <= now && now - input < 48ms ? now : 0ns;
    }

    Ns takeDelay(Ns now, Ns period, int refreshMhz)
    {
        using namespace std::chrono_literals;
        const Ns pulse = m_firstPulse;
        m_firstPulse = 0ns;
        if (pulse == 0ns || now < pulse || now - pulse >= 2 * period ||
            period < 4ms || period > 8500us || refreshMhz < 117000) {
            return 0ns;
        }
        return std::max<Ns>(1ms, pulse + period - now);
    }

private:
    Ns m_firstPulse{0};
};

} // namespace mojito_hwc
