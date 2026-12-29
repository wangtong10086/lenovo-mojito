// SPDX-License-Identifier: Apache-2.0
/* PID 1 for the isolated QEMU check only. Never installed in a ROM or rootfs. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

static void finish(int ok)
{
    puts(ok ? "MOJITO_GUEST_PASS" : "MOJITO_GUEST_FAIL");
    reboot(RB_POWER_OFF);
    _exit(1);
}

static void check(int ok, const char *what)
{
    if (!ok) {
        perror(what);
        finish(0);
    }
}

static void module(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    check(fd >= 0 && syscall(SYS_finit_module, fd, "", 0) == 0, path);
    close(fd);
}

static void run(const char *name, char *const args[])
{
    printf("Starting %s\n", name);
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        char *const env[] = {
            "PATH=/run:/opt/darling/bin:/usr/local/bin:/usr/bin:/bin", "LD_LIBRARY_PATH=/run",
            "HOME=/tmp/home", "XDG_RUNTIME_DIR=/tmp/runtime", "USER=droid",
            "LOGNAME=droid", "QT_QPA_PLATFORM=offscreen", "LANG=C.UTF-8", "TERM=xterm", NULL
        };
        if (chdir("/guest") || chroot(".") || chdir("/") ||
            setgroups(0, NULL) || setgid(100) || setuid(1000) || getuid() != 1000) {
            perror("enter guest");
            _exit(125);
        }
        execve(args[0], args, env);
        perror(args[0]);
        _exit(126);
    }
    int status;
    check(waitpid(pid, &status, 0) == pid, "waitpid");
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("Program %s failed with status %#x\n", name, status);
        finish(0);
    }
    printf("Passed %s\n", name);
}

int main(void)
{
    if (getpid() != 1)
        return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    umask(0);
    check(!mount("sysfs", "/sys", "sysfs", MS_RDONLY, NULL), "sysfs");
    module("/virtio_pci_modern_dev.ko");
    module("/virtio_pci_legacy_dev.ko");
    module("/virtio_pci.ko");
    module("/virtio_blk.ko");
    puts("Loaded four local VirtIO modules");
    for (int retry = 0; retry < 100 && access("/sys/block/vda/dev", F_OK); ++retry)
        usleep(50000);
    FILE *info = fopen("/sys/block/vda/dev", "r");
    unsigned major_id = 0, minor_id = 0;
    check(info && fscanf(info, "%u:%u", &major_id, &minor_id) == 2, "VirtIO disk");
    fclose(info);
    info = fopen("/sys/block/vda/ro", "r");
    check(info && fgetc(info) == '1', "guest drive must be read-only");
    fclose(info);
    check(!mknod("/disk", S_IFBLK | 0400, makedev(major_id, minor_id)), "disk node");
    check(!mount("/disk", "/guest", "ext4", MS_RDONLY | MS_NOSUID | MS_NODEV, "noload"), "guest ext4");
    struct statvfs st;
    check(!statvfs("/guest", &st) && (st.f_flag & ST_RDONLY), "read-only mount");
    puts("Read-only ext4 ready");
    check(!mount("proc", "/guest/proc", "proc", MS_RDONLY | MS_NOSUID | MS_NODEV, NULL), "proc");
    check(!mount("/sys", "/guest/sys", NULL, MS_BIND, NULL), "sys");
    check(!mount("/dev", "/guest/dev", NULL, MS_BIND, NULL), "dev");
    check(!mount("devpts", "/guest/dev/pts", "devpts", MS_NOSUID | MS_NOEXEC,
                 "newinstance,ptmxmode=0666,mode=0620"), "pts");
    check(!mount("tmpfs", "/guest/dev/shm", "tmpfs", MS_NOSUID | MS_NODEV, "size=64m,mode=1777"), "shm");
    check(!mount("/payload", "/guest/run", NULL, MS_BIND, NULL), "payload");
    check(!mount("tmpfs", "/guest/tmp", "tmpfs", MS_NODEV | MS_NOSUID, "size=2304m,mode=1777"), "tmpfs");
    check(!mkdir("/guest/tmp/home", 0700) && !chown("/guest/tmp/home", 1000, 100), "home");
    check(!mkdir("/guest/tmp/runtime", 0700) && !chown("/guest/tmp/runtime", 1000, 100), "runtime");
    run("Debian", (char *[]) {"/usr/bin/dpkg", "--print-architecture", NULL});
    run("btop", (char *[]) {"/run/btop", "--version", NULL});
    run("PipeWire", (char *[]) {"/usr/bin/pipewire", "--version", NULL});
    run("Fcitx5", (char *[]) {"/usr/bin/fcitx5", "--version", NULL});
    run("Konsole", (char *[]) {"/usr/bin/konsole", "--version", NULL});
    run("ABI", (char *[]) {"/lib/ld-linux-aarch64.so.1", "--list", "/run/kwin_wayland_mojito", NULL});
    run("KWin", (char *[]) {"/run/kwin_wayland_mojito", "--version", NULL});
    run("Darling", (char *[]) {"/opt/darling/bin/darling", "status", "--json", NULL});
    run("Mach-O", (char *[]) {"/opt/darling/bin/darling", "shell", "/usr/bin/uname", "-srm", NULL});
    finish(1);
    return 0;
}
