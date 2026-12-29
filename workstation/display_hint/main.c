// SPDX-License-Identifier: Apache-2.0
// Read the foreground transition set by mojito_sysctrl. The vendor process
// has no Linux input descriptors and never opens the desktop IPC directory.
#define LOG_TAG "MojitoDisplayHint"

#include "lease.h"
#include <errno.h>
#include <fcntl.h>
#include <log/log.h>
#include <sys/inotify.h>
#include <time.h>
#include <unistd.h>

extern int perf_lock_acq(int handle, int duration_ms, int *list, int count);
extern int perf_lock_rel(int handle);

static const char kFlag[] = "/dev/cpuctl/mojito_linux_gui/cpu.shares";

static int64_t boot_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_BOOTTIME, &ts) < 0) return -1;
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int activity(int fd) {
    char text[8];
    ssize_t n;
    do {
        n = pread(fd, text, sizeof(text), 0);
    } while (n < 0 && errno == EINTR);
    return n > 0 ? parse_activity(text, (size_t)n) : -1;
}

static int watch_activity(int fd, int notify) {
    struct DisplayHint hint = { .acquire = perf_lock_acq, .release = perf_lock_rel };
    int initial = activity(fd);
    if (initial < 0) return 1;
    // Registration and service restarts are never treated as input.
    hint.state = initial;
    int64_t next_warning = 0;
    ALOGI("Watching desktop scheduling transitions");
    for (;;) {
        union {
            struct inotify_event align;
            unsigned char data[4096];
        } events;
        ssize_t n = read(notify, events.data, sizeof(events.data));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        bool refresh = false;
        for (size_t off = 0; off < (size_t)n;) {
            const struct inotify_event *e = (const void *)(events.data+off);
            off += sizeof(*e) + e->len;
            if (e->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT))
                return 1;
            refresh |= (e->mask & (IN_MODIFY | IN_Q_OVERFLOW)) != 0;
        }
        if (!refresh) continue;
        // Read current state after draining the batch. A coalesced down/up
        // must never turn a stale event into a new boost.
        int value = activity(fd);
        int64_t now = boot_ms();
        if (value < 0 || now < 0) break;
        if (!display_activity(&hint, value, now) && now >= next_warning) {
            ALOGW("Performance HAL declined a timed hint");
            next_warning = now + 60000;
        }
    }
    return 1;
}

int main(void) {
    const int fd = open(kFlag, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    const int notify = inotify_init1(IN_CLOEXEC);
    if (fd < 0 || notify < 0 ||
            inotify_add_watch(notify, kFlag, IN_MODIFY | IN_DELETE_SELF | IN_MOVE_SELF) < 0) {
        ALOGW("Cannot watch desktop cgroup");
        return 1;
    }
    int result = watch_activity(fd, notify);
    close(notify);
    close(fd);
    return result;
}
