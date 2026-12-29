#pragma once

#include "mojito_hwc_protocol.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace mojito_hwc
{

constexpr bool isSwapchainPresentMsgType(uint16_t type) noexcept
{
    return type == SHWC_TYPE_PRESENT_FRAME
        || type == SHWC_TYPE_PRESENT_LAYERS
        || type == SHWC_TYPE_PRESENT_DIRECT_BUF;
}

// Drop any unsent (bytesSent == 0 && !fdsSent) swapchain presentation messages
// from the display.sock TX queue when a new SHWC_TYPE_SWAPCHAIN_INIT arrives,
// closing any attached fence FDs so stale slot indices from the previous
// swapchain are never transmitted into the new generation.
template <typename Queue, typename CloseFdFn>
size_t purgeQueuedSwapchainPresents(Queue &txQueue, CloseFdFn &&closeFd)
{
    size_t purged = 0;
    for (auto it = txQueue.begin(); it != txQueue.end();) {
        if (it->bytesSent != 0 || it->fdsSent
            || static_cast<size_t>(it->bytes.size()) < sizeof(ShwcMsgHeader)) {
            ++it;
            continue;
        }
        ShwcMsgHeader hdr{};
        std::memcpy(&hdr, it->bytes.data(), sizeof(hdr));
        if (hdr.magic == kShwcMagic && isSwapchainPresentMsgType(hdr.type)) {
            while (!it->fds.empty()) {
                closeFd(it->fds.front());
                it->fds.pop_front();
            }
            it = txQueue.erase(it);
            ++purged;
            continue;
        }
        ++it;
    }
    return purged;
}

} // namespace mojito_hwc
