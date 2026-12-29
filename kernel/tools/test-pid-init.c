// SPDX-License-Identifier: Apache-2.0
// Minimal arm64 /init for an emulated GKI boot. Never install in a ROM.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

/* Minimal UAPI definitions so test-pid-init stays self-contained across sysroots. */
struct test_drm_version {
    int version_major;
    int version_minor;
    int version_patchlevel;
    size_t name_len;
    char *name;
    size_t date_len;
    char *date;
    size_t desc_len;
    char *desc;
};
struct test_drm_get_cap { uint64_t capability; uint64_t value; };
struct test_drm_gem_close { uint32_t handle; uint32_t pad; };
struct test_drm_prime_handle { uint32_t handle; uint32_t flags; int32_t fd; };
struct test_drm_syncobj_create { uint32_t handle; uint32_t flags; };
struct test_drm_syncobj_destroy { uint32_t handle; uint32_t pad; };
struct test_udmabuf_create { uint32_t memfd; uint32_t flags; uint64_t offset; uint64_t size; };

#define TEST_DRM_IOCTL_VERSION            _IOWR('d', 0x00, struct test_drm_version)
#define TEST_DRM_IOCTL_GEM_CLOSE          _IOW('d', 0x09, struct test_drm_gem_close)
#define TEST_DRM_IOCTL_GET_CAP            _IOWR('d', 0x0c, struct test_drm_get_cap)
#define TEST_DRM_IOCTL_PRIME_HANDLE_TO_FD _IOWR('d', 0x2d, struct test_drm_prime_handle)
#define TEST_DRM_IOCTL_PRIME_FD_TO_HANDLE _IOWR('d', 0x2e, struct test_drm_prime_handle)
#define TEST_DRM_IOCTL_SYNCOBJ_CREATE     _IOWR('d', 0xbf, struct test_drm_syncobj_create)
#define TEST_DRM_IOCTL_SYNCOBJ_DESTROY    _IOWR('d', 0xc0, struct test_drm_syncobj_destroy)
#define TEST_UDMABUF_CREATE               _IOW('u', 0x42, struct test_udmabuf_create)
#define TEST_F_ADD_SEALS 1033
#define TEST_F_SEAL_SHRINK 0x0002

/* Self-contained aarch64 UAPI definitions for mqueue, Landlock, and Netlink. */
#ifndef __NR_mq_open
#define __NR_mq_open 180
#define __NR_mq_unlink 181
#define __NR_mq_timedsend 182
#define __NR_mq_timedreceive 183
#endif
#ifndef __NR_landlock_create_ruleset
#define __NR_landlock_create_ruleset 444
#define __NR_landlock_restrict_self 446
#endif
#define TEST_LANDLOCK_CREATE_RULESET_VERSION (1U << 0)
#define TEST_LANDLOCK_ACCESS_FS_EXECUTE      (1ULL << 0)
#define TEST_LANDLOCK_ACCESS_FS_WRITE_FILE   (1ULL << 1)
#ifndef PR_SET_NO_NEW_PRIVS
#define PR_SET_NO_NEW_PRIVS 38
#endif

struct test_mq_attr {
    long mq_flags;
    long mq_maxmsg;
    long mq_msgsize;
    long mq_curmsgs;
    long __reserved[4];
};

struct test_landlock_ruleset_attr {
    uint64_t handled_access_fs;
};

struct test_nlmsghdr {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type;
    uint16_t nlmsg_flags;
    uint32_t nlmsg_seq;
    uint32_t nlmsg_pid;
};
struct test_nlmsgerr {
    int error;
    struct test_nlmsghdr msg;
};
struct test_nlattr {
    uint16_t nla_len;
    uint16_t nla_type;
};
struct test_sockaddr_nl {
    uint16_t nl_family;
    uint16_t nl_pad;
    uint32_t nl_pid;
    uint32_t nl_groups;
};
struct test_nfgenmsg {
    uint8_t nfgen_family;
    uint8_t version;
    uint16_t res_id;
};
struct test_ifinfomsg {
    unsigned char ifi_family;
    unsigned char __ifi_pad;
    unsigned short ifi_type;
    int ifi_index;
    unsigned ifi_flags;
    unsigned ifi_change;
};

#define TEST_NETLINK_ROUTE      0
#define TEST_NETLINK_NETFILTER  12
#define TEST_NLMSG_ERROR        2
#define TEST_NLMSG_ALIGN(len)   (((len) + 3U) & ~3U)
#define TEST_NLA_ALIGN(len)     (((len) + 3U) & ~3U)
#define TEST_NLM_F_REQUEST      0x0001
#define TEST_NLM_F_ACK          0x0004
#define TEST_NLM_F_EXCL         0x0200
#define TEST_NLM_F_CREATE       0x0400
#define TEST_NFNL_SUBSYS_NFTABLES 10
#define TEST_NFNL_MSG_BATCH_BEGIN 0x10
#define TEST_NFNL_MSG_BATCH_END   0x11
#define TEST_NFT_MSG_NEWTABLE   0
#define TEST_NFT_MSG_NEWCHAIN   3
#define TEST_NFT_MSG_GETCHAIN   4
#define TEST_NFTA_CHAIN_TABLE   1
#define TEST_NFTA_CHAIN_NAME    3
#define TEST_NFTA_CHAIN_HOOK    4
#define TEST_NFTA_CHAIN_TYPE    7
#define TEST_NFTA_HOOK_HOOKNUM  1
#define TEST_NFTA_HOOK_PRIORITY 2
#define TEST_NF_INET_POST_ROUTING 4
#define TEST_NFTA_TABLE_NAME    1
#define TEST_NFPROTO_INET       1
#define TEST_RTM_NEWLINK        16
#define TEST_IFLA_IFNAME        3
#define TEST_IFLA_LINK          5
#define TEST_IFLA_LINKINFO      18
#define TEST_IFLA_INFO_KIND     1
#define TEST_NLA_F_NESTED       (1U << 15)

static void check(int ok, const char *what);

static void write_file_str(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        perror(path);
        _exit(1);
    }
    size_t len = strlen(val);
    if ((size_t)write(fd, val, len) != len) {
        perror(path);
        close(fd);
        _exit(1);
    }
    close(fd);
}

static void check_mojito_drm(void)
{
    struct stat st;
    check(stat("/sys/class/drm/card0", &st) != 0 && errno == ENOENT, "card0 must not exist");
    check(stat("/sys/class/drm/card1", &st) != 0 && errno == ENOENT, "card1 must not exist");
    check(stat("/sys/class/drm/renderD128", &st) != 0 && errno == ENOENT, "renderD128 must not exist");
    check(stat("/sys/class/drm/renderD129", &st) == 0, "renderD129 sysfs");
    check(stat("/sys/dev/char/226:129", &st) == 0, "226:129 sysfs");

    int drm_fd = open("/dev/dri/renderD129", O_RDWR | O_CLOEXEC);
    check(drm_fd >= 0, "open /dev/dri/renderD129");

    char name[32] = {0}, date[32] = {0}, desc[64] = {0};
    struct test_drm_version ver = {
        .name_len = sizeof(name) - 1, .name = name,
        .date_len = sizeof(date) - 1, .date = date,
        .desc_len = sizeof(desc) - 1, .desc = desc,
    };
    check(ioctl(drm_fd, TEST_DRM_IOCTL_VERSION, &ver) == 0, "DRM_IOCTL_VERSION");
    check(strcmp(name, "mojito") == 0, "driver name == mojito");

    struct test_drm_get_cap cap = { .capability = 5 /* DRM_CAP_PRIME */ };
    check(ioctl(drm_fd, TEST_DRM_IOCTL_GET_CAP, &cap) == 0 && cap.value == 3, "DRM_CAP_PRIME");
    cap = (struct test_drm_get_cap){ .capability = 0x13 /* DRM_CAP_SYNCOBJ */ };
    check(ioctl(drm_fd, TEST_DRM_IOCTL_GET_CAP, &cap) == 0 && cap.value == 1, "DRM_CAP_SYNCOBJ");
    cap = (struct test_drm_get_cap){ .capability = 0x14 /* DRM_CAP_SYNCOBJ_TIMELINE */ };
    check(ioctl(drm_fd, TEST_DRM_IOCTL_GET_CAP, &cap) == 0 && cap.value == 1, "DRM_CAP_SYNCOBJ_TIMELINE");

    struct test_drm_syncobj_create sc = {0};
    check(ioctl(drm_fd, TEST_DRM_IOCTL_SYNCOBJ_CREATE, &sc) == 0 && sc.handle != 0, "SYNCOBJ_CREATE");
    struct test_drm_syncobj_destroy sd = { .handle = sc.handle };
    check(ioctl(drm_fd, TEST_DRM_IOCTL_SYNCOBJ_DESTROY, &sd) == 0, "SYNCOBJ_DESTROY");

    /* Allocate a real kernel dma-buf via udmabuf and verify PRIME import/dedup/export/close. */
    FILE *fp = fopen("/sys/class/misc/udmabuf/dev", "r");
    check(fp != NULL, "udmabuf sysfs dev");
    unsigned maj = 0, min = 0;
    check(fscanf(fp, "%u:%u", &maj, &min) == 2, "parse udmabuf dev");
    fclose(fp);
    check(mknod("/dev/udmabuf", S_IFCHR | 0666, makedev(maj, min)) == 0, "mknod udmabuf");

    int ufd = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    check(ufd >= 0, "open udmabuf");
    int mfd = memfd_create("prime-test", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    check(mfd >= 0 && ftruncate(mfd, 4096) == 0, "memfd");
    check(fcntl(mfd, TEST_F_ADD_SEALS, TEST_F_SEAL_SHRINK) == 0, "seal memfd");
    struct test_udmabuf_create uc = { .memfd = (uint32_t)mfd, .flags = 1 /* CLOEXEC */, .offset = 0, .size = 4096 };
    int dmabuf = ioctl(ufd, TEST_UDMABUF_CREATE, &uc);
    check(dmabuf >= 0, "UDMABUF_CREATE");
    close(mfd);
    close(ufd);

    struct stat st_in, st_out;
    check(fstat(dmabuf, &st_in) == 0 && st_in.st_size == 4096, "fstat dmabuf");

    struct test_drm_prime_handle p1 = { .fd = dmabuf };
    struct test_drm_prime_handle p2 = { .fd = dmabuf };
    check(ioctl(drm_fd, TEST_DRM_IOCTL_PRIME_FD_TO_HANDLE, &p1) == 0 && p1.handle != 0, "PRIME_FD_TO_HANDLE #1");
    check(ioctl(drm_fd, TEST_DRM_IOCTL_PRIME_FD_TO_HANDLE, &p2) == 0 && p2.handle == p1.handle, "PRIME_FD_TO_HANDLE dedup");

    struct test_drm_prime_handle pe = { .handle = p1.handle, .flags = O_CLOEXEC | O_RDWR, .fd = -1 };
    check(ioctl(drm_fd, TEST_DRM_IOCTL_PRIME_HANDLE_TO_FD, &pe) == 0 && pe.fd >= 0, "PRIME_HANDLE_TO_FD");
    check(fstat(pe.fd, &st_out) == 0 && st_out.st_ino == st_in.st_ino && st_out.st_size == 4096, "re-exported dmabuf matches");

    struct test_drm_gem_close gc = { .handle = p1.handle };
    check(ioctl(drm_fd, TEST_DRM_IOCTL_GEM_CLOSE, &gc) == 0, "GEM_CLOSE");
    close(pe.fd);
    close(dmabuf);
    close(drm_fd);
    puts("Mojito virtual DRM renderD129: yes");
}

static void finish(int result)
{
    if (getpid() != 1 || getppid() != 0)
        _exit(1);
    printf("MOJITO_GKI_%s\n", result ? "FAIL" : "PASS");
    reboot(RB_POWER_OFF);
    _exit(1);
}

static void check(int ok, const char *what)
{
    if (!ok) {
        perror(what);
        finish(1);
    }
}

static ino_t ns_inode(const char *path)
{
    struct stat st;
    check(!stat(path, &st), path);
    return st.st_ino;
}

static size_t append_nla(unsigned char *buf, size_t off, uint16_t type,
                         const void *data, size_t len)
{
    struct test_nlattr attr = {
        .nla_len = (uint16_t)(sizeof(struct test_nlattr) + len),
        .nla_type = type,
    };
    memcpy(buf + off, &attr, sizeof(attr));
    if (len)
        memcpy(buf + off + sizeof(attr), data, len);
    return off + TEST_NLA_ALIGN(attr.nla_len);
}

static int nl_exchange(int fd, const void *buf, size_t len, uint32_t seq, uint16_t expected)
{
    struct test_sockaddr_nl dst = { .nl_family = AF_NETLINK };
    if (sendto(fd, buf, len, 0, (struct sockaddr *)&dst, sizeof(dst)) != (ssize_t)len)
        return -1;
    _Alignas(struct test_nlmsghdr) unsigned char resp[4096];
    ssize_t n = recv(fd, resp, sizeof(resp), 0);
    if (n < (ssize_t)sizeof(struct test_nlmsghdr))
        return -1;
    struct test_nlmsghdr *h = (struct test_nlmsghdr *)resp;
    if (h->nlmsg_len > (size_t)n || h->nlmsg_len < sizeof(*h)) {
        errno = EPROTO;
        return -1;
    }
    if (h->nlmsg_type == TEST_NLMSG_ERROR) {
        if (h->nlmsg_len < sizeof(*h) + sizeof(struct test_nlmsgerr)) {
            errno = EPROTO;
            return -1;
        }
        struct test_nlmsgerr *err = (struct test_nlmsgerr *)(resp + sizeof(*h));
        if (err->error != 0) {
            errno = -err->error;
            return -1;
        }
    }
    if (h->nlmsg_seq != seq || h->nlmsg_type != expected) {
        errno = EPROTO;
        return -1;
    }
    return 0;
}

static int rtnl_add_link(int fd, uint32_t seq, const char *ifname,
                         const char *kind, int link_ifindex)
{
    unsigned char buf[512];
    memset(buf, 0, sizeof(buf));
    struct test_nlmsghdr *nlh = (struct test_nlmsghdr *)buf;
    nlh->nlmsg_type = TEST_RTM_NEWLINK;
    nlh->nlmsg_flags = TEST_NLM_F_REQUEST | TEST_NLM_F_ACK |
                       TEST_NLM_F_CREATE | TEST_NLM_F_EXCL;
    nlh->nlmsg_seq = seq;
    size_t off = TEST_NLMSG_ALIGN(sizeof(*nlh));
    struct test_ifinfomsg *ifi = (struct test_ifinfomsg *)(buf + off);
    ifi->ifi_family = AF_UNSPEC;
    off += TEST_NLMSG_ALIGN(sizeof(*ifi));

    off = append_nla(buf, off, TEST_IFLA_IFNAME, ifname, strlen(ifname) + 1);
    if (link_ifindex > 0) {
        uint32_t idx = (uint32_t)link_ifindex;
        off = append_nla(buf, off, TEST_IFLA_LINK, &idx, sizeof(idx));
    }
    size_t info_off = off;
    struct test_nlattr info_hdr = {
        .nla_len = sizeof(struct test_nlattr),
        .nla_type = (uint16_t)(TEST_IFLA_LINKINFO | TEST_NLA_F_NESTED),
    };
    memcpy(buf + info_off, &info_hdr, sizeof(info_hdr));
    off += sizeof(info_hdr);
    off = append_nla(buf, off, TEST_IFLA_INFO_KIND, kind, strlen(kind) + 1);
    info_hdr.nla_len = (uint16_t)(off - info_off);
    memcpy(buf + info_off, &info_hdr, sizeof(info_hdr));

    nlh->nlmsg_len = (uint32_t)off;
    return nl_exchange(fd, buf, off, seq, TEST_NLMSG_ERROR);
}

static void check_user_ns_and_sandbox(void)
{
    ino_t init_user = ns_inode("/proc/self/ns/user");
    ino_t init_ipc = ns_inode("/proc/self/ns/ipc");
    int status = 0;

    pid_t pid = fork();
    check(pid >= 0, "fork userns");
    if (pid == 0) {
        if (setresgid(1000, 1000, 1000) != 0 || setresuid(1000, 1000, 1000) != 0)
            _exit(2);
        if (prctl(PR_SET_DUMPABLE, 1, 0, 0, 0) != 0)
            _exit(2);
        if (unshare(CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID |
                    CLONE_NEWIPC | CLONE_NEWNET) != 0) {
            perror("unshare unprivileged");
            _exit(3);
        }
        write_file_str("/proc/self/setgroups", "deny");
        write_file_str("/proc/self/uid_map", "0 1000 1\n");
        write_file_str("/proc/self/gid_map", "0 1000 1\n");
        if (getuid() != 0 || getgid() != 0)
            _exit(4);

        struct stat st_u, st_i;
        if (stat("/proc/self/ns/user", &st_u) != 0 || st_u.st_ino == init_user)
            _exit(5);
        if (stat("/proc/self/ns/ipc", &st_i) != 0 || st_i.st_ino == init_ipc)
            _exit(6);

        pid_t inner = fork();
        if (inner < 0)
            _exit(7);
        if (inner == 0) {
            if (getpid() != 1)
                _exit(8);
            if (mount("tmpfs", "/tmp_sb", "tmpfs", 0, "size=16m") != 0) {
                perror("mount tmpfs in userns");
                _exit(9);
            }
            if (mkdir("/tmp_sb/proc", 0755) != 0 ||
                mount("proc", "/tmp_sb/proc", "proc", 0, NULL) != 0) {
                perror("mount proc in userns");
                _exit(10);
            }
            struct stat st_p;
            if (stat("/tmp_sb/proc/1/stat", &st_p) != 0)
                _exit(11);

            /* TMPFS_XATTR verification */
            int xfd = open("/tmp_sb/xfile", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
            if (xfd < 0)
                _exit(12);
            close(xfd);
            if (setxattr("/tmp_sb/xfile", "user.mojito", "ok", 2, 0) != 0) {
                perror("setxattr tmpfs");
                _exit(13);
            }
            char xbuf[8] = {0};
            if (getxattr("/tmp_sb/xfile", "user.mojito", xbuf, sizeof(xbuf)) != 2 ||
                memcmp(xbuf, "ok", 2) != 0)
                _exit(14);

            /* POSIX_MQUEUE verification in isolated IPC_NS */
            if (mkdir("/tmp_sb/mq", 0755) != 0 ||
                mount("mqueue", "/tmp_sb/mq", "mqueue", 0, NULL) != 0) {
                perror("mount mqueue in ipcns");
                _exit(15);
            }
            struct test_mq_attr ma = { .mq_maxmsg = 4, .mq_msgsize = 32 };
            long mq = syscall(__NR_mq_open, "mojito_q", O_CREAT | O_RDWR, 0600, &ma);
            if (mq < 0) {
                perror("mq_open");
                _exit(16);
            }
            if (syscall(__NR_mq_timedsend, mq, "hi", 2, 0, NULL) != 0) {
                perror("mq_timedsend");
                _exit(17);
            }
            char qbuf[32] = {0};
            unsigned prio = 0;
            if (syscall(__NR_mq_timedreceive, mq, qbuf, sizeof(qbuf), &prio, NULL) != 2 ||
                memcmp(qbuf, "hi", 2) != 0) {
                perror("mq_timedreceive");
                _exit(18);
            }
            close((int)mq);
            if (syscall(__NR_mq_unlink, "mojito_q") != 0)
                _exit(19);
            _exit(0);
        }
        int ist = 0;
        if (waitpid(inner, &ist, 0) != inner || !WIFEXITED(ist) || WEXITSTATUS(ist) != 0)
            _exit(WIFEXITED(ist) ? WEXITSTATUS(ist) : 20);
        _exit(0);
    }
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "unprivileged userns/ipc/mqueue/tmpfs_xattr");
    puts("Unprivileged USER_NS + nested NEWNS|NEWPID|NEWIPC|NEWNET: yes");
    puts("POSIX_MQUEUE in isolated IPC_NS: yes");
    puts("TMPFS_XATTR setxattr/getxattr: yes");
}

static void check_landlock(void)
{
    long abi = syscall(__NR_landlock_create_ruleset, NULL, 0,
                       TEST_LANDLOCK_CREATE_RULESET_VERSION);
    check(abi >= 3, "landlock ABI version");

    int status = 0;
    pid_t pid = fork();
    check(pid >= 0, "fork landlock");
    if (pid == 0) {
        struct test_landlock_ruleset_attr attr = {
            .handled_access_fs = TEST_LANDLOCK_ACCESS_FS_EXECUTE |
                                 TEST_LANDLOCK_ACCESS_FS_WRITE_FILE,
        };
        long rfd = syscall(__NR_landlock_create_ruleset, &attr, sizeof(attr), 0);
        if (rfd < 0) {
            perror("landlock_create_ruleset");
            _exit(2);
        }
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
            perror("PR_SET_NO_NEW_PRIVS");
            _exit(3);
        }
        if (syscall(__NR_landlock_restrict_self, (int)rfd, 0) != 0) {
            perror("landlock_restrict_self");
            _exit(4);
        }
        close((int)rfd);
        /* Opening /dev/null for write should now be denied (EACCES) by Landlock. */
        int wfd = open("/dev/null", O_WRONLY);
        if (wfd >= 0 || errno != EACCES) {
            if (wfd >= 0)
                close(wfd);
            _exit(5);
        }
        _exit(0);
    }
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "landlock enforce");
    printf("Landlock LSM ABI v%ld enforce: yes\n", abi);
}

/* QEMU-only. Install an empty NAT base chain in a private network namespace.
 * The inet, ip and ip6 families use separate chain registrations. */
static size_t nft_header(unsigned char *buf, size_t start, uint16_t type, uint8_t family,
                         uint16_t flags, uint32_t seq)
{
    const int control = type == TEST_NFNL_MSG_BATCH_BEGIN || type == TEST_NFNL_MSG_BATCH_END;
    struct test_nlmsghdr msg = {
        .nlmsg_len = sizeof(msg) + sizeof(struct test_nfgenmsg),
        .nlmsg_type = control ? type : (TEST_NFNL_SUBSYS_NFTABLES << 8) | type,
        .nlmsg_flags = TEST_NLM_F_REQUEST | flags,
        .nlmsg_seq = seq,
    };
    struct test_nfgenmsg info = {
        .nfgen_family = family,
        .res_id = control ? htons(TEST_NFNL_SUBSYS_NFTABLES) : 0,
    };
    memcpy(buf + start, &msg, sizeof(msg));
    memcpy(buf + start + sizeof(msg), &info, sizeof(info));
    return start + msg.nlmsg_len;
}

static int check_nft_nat(int fd, uint8_t family, uint32_t seq)
{
    static const char table[] = "mojito_smoke", chain[] = "post";
    unsigned char batch[512] = {0}, hook[32] = {0};
    uint32_t number = htonl(TEST_NF_INET_POST_ROUTING), priority = htonl(100);
    size_t hooklen = append_nla(hook, 0, TEST_NFTA_HOOK_HOOKNUM, &number, sizeof(number));
    hooklen = append_nla(hook, hooklen, TEST_NFTA_HOOK_PRIORITY, &priority, sizeof(priority));
    size_t start = nft_header(batch, 0, TEST_NFNL_MSG_BATCH_BEGIN, AF_UNSPEC, 0, seq);
    size_t off = nft_header(batch, start, TEST_NFT_MSG_NEWTABLE, family, TEST_NLM_F_CREATE, seq+1);
    off = append_nla(batch, off, TEST_NFTA_TABLE_NAME, table, sizeof(table));
    uint32_t len = off - start;
    memcpy(batch + start, &len, sizeof(len));

    start = off;
    off = nft_header(batch, start, TEST_NFT_MSG_NEWCHAIN, family,
                     TEST_NLM_F_CREATE | TEST_NLM_F_ACK, seq+2);
    off = append_nla(batch, off, TEST_NFTA_CHAIN_TABLE, table, sizeof(table));
    off = append_nla(batch, off, TEST_NFTA_CHAIN_NAME, chain, sizeof(chain));
    off = append_nla(batch, off, TEST_NFTA_CHAIN_TYPE, "nat", sizeof("nat"));
    off = append_nla(batch, off, TEST_NFTA_CHAIN_HOOK | TEST_NLA_F_NESTED, hook, hooklen);
    len = off - start;
    memcpy(batch + start, &len, sizeof(len));
    off = nft_header(batch, off, TEST_NFNL_MSG_BATCH_END, AF_UNSPEC, 0, seq+3);
    if (nl_exchange(fd, batch, off, seq+2, TEST_NLMSG_ERROR) != 0)
        return -1;

    memset(batch, 0, sizeof(batch));
    off = nft_header(batch, 0, TEST_NFT_MSG_GETCHAIN, family, 0, seq+4);
    off = append_nla(batch, off, TEST_NFTA_CHAIN_TABLE, table, sizeof(table));
    off = append_nla(batch, off, TEST_NFTA_CHAIN_NAME, chain, sizeof(chain));
    len = off;
    memcpy(batch, &len, sizeof(len));
    return nl_exchange(fd, batch, off, seq+4,
                       (TEST_NFNL_SUBSYS_NFTABLES << 8) | TEST_NFT_MSG_NEWCHAIN);
}

static void check_container_net(void)
{
    int status = 0;
    pid_t pid = fork();
    check(pid >= 0, "fork container_net");
    if (pid == 0) {
        if (unshare(CLONE_NEWNET) != 0) {
            perror("unshare CLONE_NEWNET");
            _exit(2);
        }

        /* 1. nf_tables batch commit (exercises nft_pernet->gencursor flip!) */
        int nfd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, TEST_NETLINK_NETFILTER);
        if (nfd < 0) {
            perror("socket NETLINK_NETFILTER");
            _exit(3);
        }
        struct test_sockaddr_nl local = { .nl_family = AF_NETLINK };
        if (bind(nfd, (struct sockaddr *)&local, sizeof(local)) != 0)
            _exit(4);

        const uint8_t families[] = { TEST_NFPROTO_INET, AF_INET, AF_INET6 };
        for (size_t i = 0; i < sizeof(families); ++i) {
            if (check_nft_nat(nfd, families[i], 1 + 5 * i)) {
                fprintf(stderr, "nf_tables family %u NAT: %s\n", families[i], strerror(errno));
                _exit(5);
            }
        }
        close(nfd);

        /* 2. rtnetlink dummy + macvlan + ipvlan + bridge + br_netfilter */
        int rfd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, TEST_NETLINK_ROUTE);
        if (rfd < 0 || bind(rfd, (struct sockaddr *)&local, sizeof(local)) != 0)
            _exit(7);
        if (rtnl_add_link(rfd, 1, "dum0", "dummy", 0) != 0 ||
            rtnl_add_link(rfd, 2, "dum1", "dummy", 0) != 0) {
            perror("rtnl add dummy");
            _exit(8);
        }
        int iofd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        struct ifreq ifr0, ifr1;
        memset(&ifr0, 0, sizeof(ifr0));
        memset(&ifr1, 0, sizeof(ifr1));
        strcpy(ifr0.ifr_name, "dum0");
        strcpy(ifr1.ifr_name, "dum1");
        if (iofd < 0 || ioctl(iofd, SIOCGIFINDEX, &ifr0) != 0 || ifr0.ifr_ifindex <= 0 ||
            ioctl(iofd, SIOCGIFINDEX, &ifr1) != 0 || ifr1.ifr_ifindex <= 0) {
            perror("SIOCGIFINDEX dum0/dum1");
            _exit(9);
        }
        close(iofd);
        if (rtnl_add_link(rfd, 3, "mv0", "macvlan", ifr0.ifr_ifindex) != 0) {
            perror("rtnl add macvlan");
            _exit(10);
        }
        if (rtnl_add_link(rfd, 4, "iv0", "ipvlan", ifr1.ifr_ifindex) != 0) {
            perror("rtnl add ipvlan");
            _exit(11);
        }
        if (rtnl_add_link(rfd, 5, "br0", "bridge", 0) != 0) {
            perror("rtnl add bridge");
            _exit(12);
        }
        close(rfd);

        struct stat st_brnf;
        if (stat("/proc/sys/net/bridge/bridge-nf-call-iptables", &st_brnf) != 0) {
            perror("bridge-nf-call-iptables");
            _exit(13);
        }
        _exit(0);
    }
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "container networking (nf_tables/macvlan/ipvlan/bridge/br_netfilter)");
    puts("nf_tables inet/ip/ip6 NAT chains created and read: yes");
    puts("Container net (macvlan/ipvlan/bridge/br_netfilter): yes");
}

static void check_vhost_net(void)
{
    struct stat st;
    check(stat("/sys/class/misc/vhost-net/dev", &st) == 0, "vhost-net sysfs");
    puts("vhost-net misc device: yes");
}

static ino_t parent_net, parent_pid;
static unsigned char child_stack[1 << 18];

#define GIB (1UL << 30)
#define ALIGNMENT (4 * GIB)
#define LIMIT_39 (512 * GIB)
#define PRIVATE (MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE)
#define HINT ((void *)(12UL << 40))

/* Desktop V8 overallocates, then trims both sides to align to 4 GiB.
 * Like WebGPU, use a shared mapping whose hint exceeds a 39-bit VA.
 * The runtime may retry a smaller reservation on ENOMEM, but cannot
 * move the arena after the kernel accepted it.
 */
static int check_transfer(unsigned long gb)
{
    const size_t page = getpagesize();
    const size_t arena_size = gb * GIB;
    const size_t span = arena_size + ALIGNMENT - page;
    const size_t size = 64UL << 20;
    void *raw = mmap(HINT, span, PROT_NONE, PRIVATE, -1, 0);
    if (raw == MAP_FAILED)
        return errno == ENOMEM ? -1 : 1;
    size_t prefix = (-(uintptr_t)raw) & (ALIGNMENT - 1);
    unsigned char *arena = (unsigned char *)raw + prefix;
    size_t suffix = span - arena_size - prefix;
    if ((prefix && munmap(raw, prefix)) ||
        (suffix && munmap(arena + arena_size, suffix)))
        return 1;
    if (mmap(arena, arena_size, PROT_NONE, PRIVATE | MAP_FIXED_NOREPLACE, -1, 0)
            != MAP_FAILED || errno != EEXIST)
        return 1;
    int fd = memfd_create("transfer", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size))
        return 1;
    unsigned char *data = mmap((void *)(1UL << 40), size, PROT_READ | PROT_WRITE,
                               MAP_SHARED, fd, 0);
    close(fd);
    if (data == MAP_FAILED)
        return 1;
    int ok = (uintptr_t)data >= (uintptr_t)arena + arena_size;
    printf("WebGPU shared pages after %lu GiB reservation: %s\n", gb, ok ? "yes" : "no");
    data[0] = 0x35;
    data[size - 1] = 0x5a;
    return munmap(data, size) || munmap(arena, arena_size) || !ok;
}

static int block(size_t start, size_t end)
{
    return mmap((void *)start, end - start, PROT_NONE,
                PRIVATE | MAP_FIXED_NOREPLACE, -1, 0) != (void *)start;
}

/* Leave a single 132 GiB - one page hole below the mmap base. Taking
 * it as-is makes V8 place a 128 GiB arena flush against the upper VMA.
 * All other gaps below this VMA are smaller than 64 GiB. This test is
 * always the last action of a disposable process in the QEMU guest. */
static int fragmented(int nested)
{
    const size_t page = getpagesize();
    const size_t span = 132 * GIB - page;
    const size_t base = 256 * GIB + page;
    void *top = mmap(NULL, page, PROT_NONE, PRIVATE, -1, 0);
    if (top == MAP_FAILED || (uintptr_t)top <= base + span || (uintptr_t)top >= LIMIT_39)
        return 1;
    for (size_t i = 64; i <= 256; i += 64)
        if (block(i * GIB, i * GIB + page))
            return 1;
    if (block(base + span, (uintptr_t)top))
        return 1;
    // The initial PID namespace and ordinary child mappings must still
    // be able to use the available slot in full.
    void *p = mmap(HINT, span, PROT_NONE, nested ? MAP_PRIVATE | MAP_ANONYMOUS : PRIVATE, -1, 0);
    if (p != (void *)base || munmap(p, span))
        return 1;
    if (!nested) {
        puts("Initial PID namespace exact fit: yes");
        return 0;
    }
    puts("Ordinary child exact fit: yes");
    int result = check_transfer(128);
    if (result == -1) {
        puts("Fragmented layout: retry smaller aligned arena");
        result = check_transfer(64);
    }
    if (!result)
        puts("Fragmented layout shared transfer: yes");
    return result;
}

static int child(void *unused)
{
    struct stat net, pid;
    (void)unused;
    if (getpid() != 1 || getppid() != 0 ||
        stat("/proc/self/ns/net", &net) || net.st_ino == parent_net ||
        stat("/proc/self/ns/pid", &pid) || pid.st_ino == parent_pid)
        return 1;
    printf("PID and network namespaces created, inner PID=%d PPID=%d\n", getpid(), getppid());
    return check_transfer(64) || check_transfer(128) || check_transfer(256) || fragmented(1);
}

int main(void)
{
    struct utsname kernel;
    int status;
    setbuf(stdout, NULL);
    check(getpid() == 1 && !uname(&kernel), "must be /init");
    printf("Testing %s\n", kernel.release);
    check(!mount("proc", "/proc", "proc", 0, NULL), "mount proc");
    check(!mount("sysfs", "/sys", "sysfs", 0, NULL), "mount sysfs");
    const char *files[] = {"/can.ko", "/can-raw.ko", "/8021q.ko", NULL};
    for (int i = 0; files[i]; ++i) {
        int fd = open(files[i], O_RDONLY | O_CLOEXEC);
        check(fd >= 0 && syscall(SYS_finit_module, fd, "", 0) == 0, files[i]);
        close(fd);
        printf("Loaded original %s\n", files[i]);
    }
    pid_t control = fork();
    check(control >= 0, "fork");
    if (!control)
        _exit(fragmented(0));
    check(waitpid(control, &status, 0) == control && WIFEXITED(status) &&
          WEXITSTATUS(status) == 0, "initial namespace layout");
    parent_net = ns_inode("/proc/self/ns/net");
    parent_pid = ns_inode("/proc/self/ns/pid");
    pid_t pid = clone(child, child_stack + sizeof(child_stack),
                      CLONE_NEWPID | CLONE_NEWNET | SIGCHLD, NULL);
    check(pid > 1, "clone");
    check(waitpid(pid, &status, 0) == pid, "waitpid");
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        finish(1);
    check_mojito_drm();
    check_user_ns_and_sandbox();
    check_landlock();
    check_container_net();
    check_vhost_net();
    finish(0);
    return 1;
}
