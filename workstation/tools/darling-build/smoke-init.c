// SPDX-License-Identifier: Apache-2.0
// Minimal PID 1 for a throw-away QEMU initramfs. The normal suite is unprivileged.
#define _GNU_SOURCE
#include <asm/hwcap.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void finish(const char *message) {
    puts(message);
    fflush(NULL);
    reboot(RB_POWER_OFF);
    _exit(1);
}

static void run(const char *exe, int needs_dir) {
    char dir[] = "/tmp/test-XXXXXX";
    int guest_root = 0;
#ifdef MOJITO_VM_NAMESPACE_CHECK
    // Only the isolated supplemental boot contains this code. A range of
    // namespace IDs needs a privileged writer inside the disposable guest.
    guest_root = !strcmp(exe, "/tests/dserver_run_mode_test");
    if (needs_dir || (!guest_root && strcmp(exe, "/tests/mldr_native_fork_test"))) _exit(124);
#endif
    if (setgroups(0, NULL) || (!guest_root && (setgid(1000) || setuid(1000))) || !mkdtemp(dir)
        || chdir(dir) || setenv("HOME", dir, 1) || setenv("TMPDIR", dir, 1)
        || setenv("PATH", "/bin:/usr/bin", 1)) {
        perror("case setup");
        _exit(125);
    }
#ifdef MOJITO_VM_NAMESPACE_CHECK
    printf("GUEST_UID %u %s\n", (unsigned)geteuid(), exe);
#endif
    alarm(needs_dir == 2 ? 100 : 15);
    execl(exe, exe, needs_dir == 2 ? "/lib/libdarling-fexcore.so" : (needs_dir ? dir : NULL), (char *)NULL);
    perror(exe);
    _exit(126);
}

// Some QEMU builds advertise FEAT_LRCPC2 but zero-extend the signed
// displacement. Both possible destinations are inside our scratch array.
// Check the guest CPU before attributing stack corruption to the translator.
static int check_cpu(void) {
    if (!(getauxval(AT_HWCAP) & HWCAP_ILRCPC)) return 1;
    uint64_t cells[96] = {0};
    uint64_t *base = cells + 32;
    const uint64_t token = 0x713251ab;
    uint64_t readback;
    __asm__ volatile(".arch armv8.4-a\n"
                     "stlur %x1, [%x2, #-64]\n"
                     "ldapur %x0, [%x2, #-64]\n"
                     ".arch armv8-a\n"
                     : "=&r"(readback) : "r"(token), "r"(base) : "memory");
    return readback == token && base[-8] == token && !base[56];
}

int main(void) {
    if (getpid() != 1) return 2;
    setbuf(stdout, NULL);
    if (!check_cpu()) finish("MOJITO_VM_CPU_FAIL LRCPC2 offset, use a corrected QEMU build");
    if (mount("proc", "/proc", "proc", 0, NULL) ||
        mount("sysfs", "/sys", "sysfs", 0, NULL) ||
        mount("tmpfs", "/tmp", "tmpfs", 0, "mode=1777,size=256m") ||
        mount("tmpfs", "/dev/shm", "tmpfs", 0, "mode=1777,size=64m")) {
        perror("mount");
        finish("MOJITO_INIT_FAIL");
    }
    // Two CTest senders enqueue 40 datagrams before receiving any. Linux
    // defaults to 10. Match this fixture only inside the disposable VM.
    FILE *queue = fopen("/proc/sys/net/unix/max_dgram_qlen", "w");
    if (!queue || fprintf(queue, "64\n") <= 0 || fclose(queue))
        finish("MOJITO_QUEUE_FAIL");
    FILE *list = fopen("/suite", "r");
    if (!list) finish("MOJITO_LIST_FAIL");
    char exe[192];
    int dir, failed = 0, count = 0;
    while (fscanf(list, "%191s%d", exe, &dir) == 2) {
        int capture = open("/tmp/output", O_CREAT|O_TRUNC|O_RDWR|O_CLOEXEC, 0600);
        if (capture < 0) finish("MOJITO_OUTPUT_FAIL");
        printf("START %s\n", exe);
        pid_t pid = fork();
        if (pid < 0) finish("MOJITO_FORK_FAIL");
        if (!pid) {
            if (dup2(capture, 1) < 0 || dup2(capture, 2) < 0) _exit(123);
            run(exe, dir);
        }
        int status;
        pid_t done;
        do {
            done = waitpid(pid, &status, 0);
        } while (done < 0 && errno == EINTR);
        if (done != pid) finish("MOJITO_WAIT_FAIL");
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        if (lseek(capture, 0, SEEK_SET) != 0) finish("MOJITO_LOG_FAIL");
        FILE *log = fdopen(capture, "r");
        if (!log) finish("MOJITO_LOG_FAIL");
        char row[384];
#ifndef MOJITO_VM_NAMESPACE_CHECK
        unsigned lines = 0;
#endif
        while (fgets(row, sizeof(row), log)) {
#ifdef MOJITO_VM_NAMESPACE_CHECK
            printf("%s: %s", exe, row);
            if (!strncmp(row, "SKIP", 4) || !strncmp(row, "FAIL", 4)) failed++;
#else
            if (!strncmp(row, "SKIP", 4) || !strncmp(row, "FAIL", 4) ||
                (code && lines++ < 8)) printf("%s: %s", exe, row);
#endif
        }
        fclose(log);
        printf("ARM64_RESULT %d %s\n", code, exe);
        failed += code != 0;
        count++;
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
    }
    printf("ARM64_TOTAL %d failures=%d\n", count, failed);
    finish(count && !failed ? "MOJITO_RUNTIME_PASS" : "MOJITO_RUNTIME_FAIL");
}
