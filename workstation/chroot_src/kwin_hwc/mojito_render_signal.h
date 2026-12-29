// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <linux/sync_file.h>
#include <sys/ioctl.h>

namespace mojito_hwc
{

// One nonblocking snapshot, only from the deferred wake diagnostic.
// A merged fence is complete at the last constituent signal. Never use the
// readback time, a pending timestamp or a partial result as a completion.
template<typename ReadInfo>
uint64_t renderSignalNs(int fd, uint64_t sampledAt, ReadInfo readInfo)
{
    if (fd < 0) {
        return 0;
    }
    std::array<sync_fence_info, 8> parts{};
    sync_file_info info{};
    info.num_fences = parts.size();
    info.sync_fence_info = reinterpret_cast<uintptr_t>(parts.data());
    if (readInfo(fd, &info) != 0 || info.status != 1
        || !info.num_fences || info.num_fences > parts.size()) {
        return 0;
    }
    uint64_t last = 0;
    for (unsigned i = 0; i < info.num_fences; ++i) {
        const auto &part = parts[i];
        if (part.status != 1 || !part.timestamp_ns || part.timestamp_ns > sampledAt) {
            return 0;
        }
        last = std::max<uint64_t>(last, part.timestamp_ns);
    }
    return last;
}

inline uint64_t renderSignalNs(int fd, uint64_t sampledAt)
{
    return renderSignalNs(fd, sampledAt, [](int handle, sync_file_info *info) {
        return ::ioctl(handle, SYNC_IOC_FILE_INFO, info);
    });
}

} // namespace mojito_hwc
