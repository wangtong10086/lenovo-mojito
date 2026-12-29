// SPDX-License-Identifier: Apache-2.0
// Linked only into the host test. Force disk failures without reserving space.
#include <sys/statvfs.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace {
bool mode(const char* name) {
    const char* selected = std::getenv("MOJITO_INSTALL_FAULT");
    return selected && !std::strcmp(selected, name);
}

int fail(int code) {
    errno = code;
    return -1;
}
}  // namespace

extern "C" {
int __real_fstatvfs(int, struct statvfs*);
ssize_t __real_write(int, const void*, size_t);
int __real_fsync(int);

int __wrap_fstatvfs(int fd, struct statvfs* info) {
    static int calls = 0;
    ++calls;
    if (mode("stat-io")) return fail(EIO);
    int rc = __real_fstatvfs(fd, info);
    if (!rc && (mode("initial-space") || (calls == 2 && mode("budget-space")))) {
        info->f_bavail = 0;
    }
    return rc;
}

ssize_t __wrap_write(int fd, const void* p, size_t size) {
    static bool started = false;
    if (fd > STDERR_FILENO && (mode("write-space") || mode("write-quota") || mode("write-io"))) {
        if (!started) {
            started = true;
            return __real_write(fd, p, 1);
        }
        return fail(mode("write-space") ? ENOSPC : mode("write-quota") ? EDQUOT : EIO);
    }
    return __real_write(fd, p, size);
}

int __wrap_fsync(int fd) {
    if (mode("sync-space")) return fail(ENOSPC);
    if (mode("sync-io")) return fail(EIO);
    return __real_fsync(fd);
}
}
