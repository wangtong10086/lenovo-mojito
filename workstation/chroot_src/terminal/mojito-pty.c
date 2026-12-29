// SPDX-License-Identifier: Apache-2.0
// Keep an interactive job's terminal writable while the display process sleeps.
// The outer PTY belongs to the emulator, the inner PTY to the shell session.
// We only forward bytes. In particular the inner line discipline and shell
// continue to handle echo, signals, process groups and foreground jobs.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { BASE = 16384, LIMIT = 8 * 1024 * 1024 };

struct queue {
    unsigned char *bytes;
    size_t start, used, capacity;
};

static size_t smaller(size_t x, size_t y) { return x < y ? x : y; }

static ssize_t read_bytes(int fd, struct queue *q)
{
    size_t tail = (q->start + q->used) % q->capacity;
    size_t avail = smaller(q->capacity - tail, q->capacity - q->used);
    ssize_t n = read(fd, q->bytes + tail, avail);
    if (n > 0)
        q->used += n;
    return n;
}

static bool flush_bytes(struct queue *q, int fd)
{
    while (q->used) {
        ssize_t n = write(fd, q->bytes + q->start, smaller(q->used, q->capacity - q->start));
        if (n <= 0)
            return n < 0 && (errno == EAGAIN || errno == EINTR);
        q->start = (q->start + n) % q->capacity;
        q->used -= n;
    }
    q->start = 0;
    return true;
}

// Grow only when the outer terminal stops accepting data. At the cap apply
// normal terminal backpressure instead of dropping or reordering output.
static void resize_output(struct queue *q, unsigned char *base)
{
    if (!q->used && q->capacity != BASE) {
        munmap(q->bytes, q->capacity);
        *q = (struct queue){ .bytes = base, .capacity = BASE };
    }
    if (q->used != q->capacity || q->capacity >= LIMIT)
        return;
    size_t size = q->capacity * 2;
    unsigned char *bytes = mmap(NULL, size, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (bytes == MAP_FAILED)
        return;
    madvise(bytes, size, MADV_DONTDUMP);
    size_t first = q->capacity - q->start;
    memcpy(bytes, q->bytes + q->start, first);
    memcpy(bytes + first, q->bytes, q->start);
    if (q->capacity > BASE)
        munmap(q->bytes, q->capacity);
    q->bytes = bytes;
    q->start = 0;
    q->capacity = size;
}

static int relay(int tty, int master, int events, pid_t child)
{
    unsigned char tx[BASE], rx[BASE];
    struct queue input = { .bytes = tx, .capacity = BASE };
    struct queue output = { .bytes = rx, .capacity = BASE };
    bool eof = false, done = false;
    int status = 0;
    for (;;) {
        if (done && eof && !output.used)
            break;
        bool readable = !eof && output.used < output.capacity;
        bool writable = !eof && !done && input.used;
        struct pollfd fds[] = {
            { .fd = tty, .events = (!done && !eof && input.used < BASE ? POLLIN : 0)
                                   | (output.used ? POLLOUT : 0) },
            { .fd = (readable || writable) ? master : -1,
              .events = (readable ? POLLIN : 0) | (writable ? POLLOUT : 0) },
            { .fd = events, .events = POLLIN },
        };
        // A background descendant may still have the terminal open when
        // the shell exits. Drain queued bytes without waiting for that fd.
        bool drain = done && readable;
        if (poll(fds, 3, drain ? 0 : -1) < 0) {
            if (errno == EINTR)
                continue;
            return 1;
        }
        if (fds[2].revents) {
            struct signalfd_siginfo info;
            if (read(events, &info, sizeof(info)) != sizeof(info))
                return 1;
            if (info.ssi_signo == SIGWINCH) {
                struct winsize ws;
                if (ioctl(tty, TIOCGWINSZ, &ws) == 0)
                    ioctl(master, TIOCSWINSZ, &ws);
            } else if (info.ssi_signo == SIGCHLD) {
                if (!done && waitpid(child, &status, WNOHANG) == child)
                    done = true;
            } else {
                return 128 + info.ssi_signo;
            }
        }
        if (fds[0].revents & (POLLNVAL | POLLERR))
            return 1;
        if (!done && !eof && (fds[0].revents & POLLIN)) {
            ssize_t n = read_bytes(tty, &input);
            if (!n || (n < 0 && errno != EAGAIN && errno != EINTR))
                return 1;
        }
        if (fds[0].revents & POLLHUP) {
            if (!done && !eof && input.used)
                (void)flush_bytes(&input, master);
            return 1;
        }
        if (!done && !eof && input.used && !flush_bytes(&input, master)) {
            if (errno != EIO)
                return 1;
            input.used = 0;
        }
        if (readable && ((fds[1].revents & (POLLIN | POLLHUP | POLLERR)) || drain)) {
            ssize_t n = read_bytes(master, &output);
            if (!n || (n < 0 && (errno == EIO || (drain && errno == EAGAIN))))
                eof = true;
            else if (n < 0 && errno != EAGAIN && errno != EINTR)
                return 1;
        }
        if (output.used && !flush_bytes(&output, tty))
            return 1;
        resize_output(&output, rx);
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static void launch(char **cmd)
{
    execvp(cmd[0], cmd);
    perror(cmd[0]);
    _exit(127);
}

int main(int argc, char **argv)
{
    // The private shell entry keeps the basename expected by terminal
    // shell integration. It never replaces the distribution's /bin/bash.
    if (!strcmp(basename(argv[0]), "bash")) {
        argv[0] = "/bin/bash";
    } else if (argc < 2) {
        fputs("Usage: mojito-pty command [args...]\n", stderr);
        return 2;
    } else {
        ++argv;
    }
    const char *setting = getenv("MOJITO_TERMINAL_RELAY");
    if (setting && !strcmp(setting, "0"))
        launch(argv);
    struct stat st[3];
    for (int i = 0; i < 3; ++i)
        if (!isatty(i) || fstat(i, &st[i]) || st[i].st_rdev != st[0].st_rdev)
            launch(argv);
    int tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
    struct termios saved, raw;
    struct winsize size;
    unsigned int dev;
    if (tty < 0 || ioctl(tty, TIOCGDEV, &dev) || dev != st[0].st_rdev ||
        tcgetpgrp(tty) != getpgrp() ||
        tcgetattr(tty, &saved) || ioctl(tty, TIOCGWINSZ, &size))
        launch(argv);
    sigset_t mask, old;
    const int signals[] = { SIGWINCH, SIGCHLD, SIGHUP, SIGINT, SIGTERM, SIGQUIT };
    sigemptyset(&mask);
    for (size_t i = 0; i < sizeof(signals)/sizeof(*signals); i++)
        sigaddset(&mask, signals[i]);
    if (sigprocmask(SIG_BLOCK, &mask, &old))
        launch(argv);
    int events = signalfd(-1, &mask, SFD_CLOEXEC);
    int master = -1;
    raw = saved;
    cfmakeraw(&raw);
    struct sigaction old_child, normal = { .sa_handler = SIG_DFL };
    if (events < 0 || sigaction(SIGCHLD, &normal, &old_child)) {
        sigprocmask(SIG_SETMASK, &old, NULL);
        launch(argv);
    }
    bool configured = tcsetattr(tty, TCSANOW, &raw) == 0;
    pid_t pid = configured ? forkpty(&master, NULL, &saved, &size) : -1;
    if (pid <= 0) {
        if (pid < 0 && configured)
            tcsetattr(tty, TCSANOW, &saved);
        sigaction(SIGCHLD, &old_child, NULL);
        sigprocmask(SIG_SETMASK, &old, NULL);
        launch(argv);
    }
    prctl(PR_SET_NAME, "mojito-pty", 0, 0, 0);
    int rc = 1;
    if (fcntl(master, F_SETFL, O_NONBLOCK) == 0)
        rc = relay(tty, master, events, pid);
    tcsetattr(tty, TCSANOW, &saved);
    close(master);
    return rc;
}
