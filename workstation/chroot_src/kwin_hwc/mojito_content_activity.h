// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QRegion>
#include <QSize>

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace mojito_hwc
{

// Input is silent both on a motionless desktop and during kinetic scrolling.
// Count only real client damage, never swapchain repairs or empty VSyncs.
class ContentActivity
{
public:
    using Time = std::chrono::nanoseconds;

    void submitted(Time now, const QRegion &damage, const QSize &logicalSize)
    {
        if (logicalSize.isEmpty() || damage.isEmpty()) {
            return;
        }

        // Sum disjoint rectangles. A blinking caret and a clock on opposite
        // edges can have a screen-sized bounding box but very little damage.
        const auto pixels = int64_t(logicalSize.width()) * logicalSize.height();
        const auto threshold = (pixels + 11) / 12;
        int64_t area = 0;
        for (const auto &rect : damage) {
            area += int64_t(rect.width()) * rect.height();
            if (area >= threshold) {
                break;
            }
        }
        // At 2x a 640x360 X11 window damages only 320x180 logical pixels.
        // A FIFO client cannot demonstrate a high frame rate while this output
        // throttles its callbacks. Give such windows a longer observation
        // period, ignoring thin panel/scrollbar damage and tiny animations.
        const bool large = area >= threshold;
        if (!large) {
            if (area < (pixels + 63) / 64) {
                return;
            }
            const auto bounds = damage.boundingRect();
            if (bounds.width() < 96 || bounds.height() < 96) {
                return;
            }
        }
        if (now <= m_last || now - m_last > std::chrono::milliseconds(75)) {
            m_count = 0;
            m_largeCount = 0;
        }
        m_last = now;
        m_largeCount = large ? std::min(m_largeCount + 1, 2) : 0;
        if (m_count < 7) {
            ++m_count;
        }
        if (m_count >= (large ? 4 : 7)) {
            m_until = now + std::chrono::milliseconds(225);
        }
    }

    bool active(Time now) const
    {
        return now >= m_last && now < m_until;
    }

    // Give the first real, substantial commit a chance to receive its
    // callback. Without this hint a FIFO client cannot get out of 20 Hz.
    bool observing(Time now) const
    {
        return m_largeCount && now >= m_last && now - m_last < std::chrono::milliseconds(75);
    }

    bool starting(Time now) const
    {
        return m_largeCount == 2 && m_count < 6 && observing(now);
    }

private:
    Time m_last{0};
    Time m_until{0};
    int m_count = 0;
    int m_largeCount = 0;
};

} // namespace mojito_hwc
