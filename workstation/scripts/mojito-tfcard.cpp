// SPDX-License-Identifier: Apache-2.0
// Mirror only vold's user-visible microSD FUSE view into the Debian workstation.
// No card file, block device or mount FD is held open while waiting for changes.
#include "tfcard_mount.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef __ANDROID__
#include <android/log.h>
#define WARN(...) __android_log_print(ANDROID_LOG_WARN, "mojito-tfcard", __VA_ARGS__)
#else
#define WARN(...) fprintf(stderr, __VA_ARGS__)
#endif

namespace {
using namespace mojito::tf;

struct Fd {
    int fd;
    explicit Fd(int descriptor) : fd(descriptor) {}
    ~Fd() { if (fd >= 0) close(fd); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    std::string path() const { return "/proc/self/fd/" + std::to_string(fd); }
};

bool readTable(Table& table) {
    FILE* f = fopen("/proc/self/mountinfo", "re");
    if (!f) return false;
    char* line = nullptr;
    size_t len = 0;
    ssize_t size;
    while ((size = getline(&line, &len, f)) > 0) {
        if (line[size - 1] != '\n') {
            table.valid = false;
            break;
        }
        table.add(std::string_view(line, size - 1));
    }
    const bool ok = feof(f) && !ferror(f);
    free(line);
    fclose(f);
    return ok;
}

constexpr int kDir = O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
bool trustedDir(int fd, dev_t device) {
    struct stat st;
    return fd >= 0 && fstat(fd, &st) == 0 && st.st_uid == 0 && st.st_dev == device &&
           (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
}

bool empty(int fd) {
    DIR* dir = fdopendir(dup(fd));
    if (!dir) return false;
    errno = 0;
    while (auto* entry = readdir(dir)) {
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
            closedir(dir);
            return false;
        }
    }
    bool ok = !errno;
    closedir(dir);
    return ok;
}

bool attach(const Mount& view) {
    // Anchor the bind to descriptors. The filesystem under /mnt/deb_root
    // is writable by guest root, so never follow guest-controlled links.
    Fd root(open(kRoot, kDir | O_PATH));
    struct stat st;
    if (root.fd < 0 || fstat(root.fd, &st) || major(st.st_dev) != 7 ||
        !trustedDir(root.fd, st.st_dev)) return false;
    if (mkdirat(root.fd, "media", 0755) && errno != EEXIST) return false;
    Fd parent(openat(root.fd, "media", kDir | O_PATH));
    if (!trustedDir(parent.fd, st.st_dev)) return false;
    if (mkdirat(parent.fd, "TF", 0555) && errno != EEXIST) return false;
    Fd dest(openat(parent.fd, "TF", kDir | O_RDONLY));
    if (!trustedDir(dest.fd, st.st_dev) || !empty(dest.fd)) return false;
    Fd src(open(view.path.c_str(), kDir | O_PATH));
    struct stat source;
    if (src.fd < 0 || fstat(src.fd, &source) ||
        source.st_dev != makedev(view.major, view.minor)) return false;
    Table latest;
    if (!readTable(latest) || decide(latest, {}) != Action::Attach ||
        !view.sameMount(*latest.source())) return false;
    return mount(src.path().c_str(), dest.path().c_str(), nullptr, MS_BIND, nullptr) == 0;
}

bool detach(const Mount& owned) {
    Table latest;
    if (!readTable(latest) || decide(latest, owned) != Action::Detach) return false;
    // Close only this mirror. Android may already have stopped the FUSE
    // daemon, so this must not depend on a successful stat of the volume.
    return umount2(kTarget, MNT_DETACH | UMOUNT_NOFOLLOW) == 0;
}

bool reconcile(std::optional<Mount>& owned) {
    Table t;
    if (!readTable(t)) return false;
    if (!t.occupied || !t.target || (owned && !owned->sameMount(*t.target))) owned.reset();
    switch (decide(t, owned)) {
        case Action::Ignore:
            return true;
        case Action::Keep:
            owned = t.target;
            return true;
        case Action::Detach:
            if (!detach(*owned)) return false;
            owned.reset();
            return true;
        case Action::Attach:
            break;
    }
    const auto src = t.source();
    if (!src || !attach(*src)) return false;
    Table after;
    if (!readTable(after) || !after.target || !after.target->sameDevice(*src)) return false;
    owned = after.target;
    return true;
}
}  // namespace

int main(int argc, char** argv) {
    const bool once = argc == 2 && strcmp(argv[1], "--once") == 0;
    if (!once && argc != 1) return 2;
    umask(022);
    Fd events(open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC));
    if (events.fd < 0) return 1;
    std::optional<mojito::tf::Mount> owned;
    bool warned = false;
    for (;;) {
        const bool ok = reconcile(owned);
        if (!ok && !warned) WARN("TF mirror unavailable, leaving existing storage intact");
        warned = !ok;
        if (once) return ok ? 0 : 1;
        // A mount table change wakes POLLPRI. No recurring scans or timers.
        struct pollfd change = {events.fd, POLLPRI, 0};
        int n;
        do {
            n = poll(&change, 1, -1);
        } while (n < 0 && errno == EINTR);
        if (n != 1 || !(change.revents & POLLPRI)) return 1;
        // vold can publish several mounts together on insertion or ejection.
        usleep(40000);
    }
}
