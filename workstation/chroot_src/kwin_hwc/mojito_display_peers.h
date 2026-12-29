// SPDX-License-Identifier: Apache-2.0
#pragma once

// Single display-server thread. The freezer reads this table only after
// suspending the entire GUI. No socket proxy, RPC or per-frame work.
#include <fcntl.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#define MOJITO_MAX_CLIENT_FD 4096
#define MOJITO_PEER_BYTES ((MOJITO_MAX_CLIENT_FD + 1) * sizeof(int32_t))
#define MOJITO_PEER_MAGIC 0x4d4a5001

static int32_t *mojito_peers;

static inline void mojito_peers_init(const char *name)
{
    int fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0)
        return;
    if (ftruncate(fd, MOJITO_PEER_BYTES) == 0) {
        void *data = mmap(NULL, MOJITO_PEER_BYTES, PROT_READ | PROT_WRITE,
                          MAP_SHARED, fd, 0);
        if (data != MAP_FAILED) {
            if (fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE | F_SEAL_GROW |
                      F_SEAL_SHRINK | F_SEAL_SEAL) == 0) {
                mojito_peers = (int32_t *)data;
                mojito_peers[0] = MOJITO_PEER_MAGIC;
                // Keep the sealed descriptor discoverable via /proc/PID/fd.
                return;
            }
            munmap(data, MOJITO_PEER_BYTES);
        }
    }
    close(fd);
}

static inline void mojito_peer_open(int fd)
{
    struct ucred cred;
    socklen_t length = sizeof(cred);
    if (!mojito_peers)
        return;
    if (fd < 0 || fd >= MOJITO_MAX_CLIENT_FD) {
        // Require conservative filtering if not all peers can be tracked.
        mojito_peers[0] = 0;
        return;
    }
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &length) < 0 ||
        length != sizeof(cred) || cred.pid <= 1)
        mojito_peers[fd + 1] = -1;
    else
        mojito_peers[fd + 1] = cred.pid;
}

static inline void mojito_peer_close(int fd)
{
    if (mojito_peers && fd >= 0 && fd < MOJITO_MAX_CLIENT_FD)
        mojito_peers[fd + 1] = 0;
}
