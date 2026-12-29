// SPDX-License-Identifier: Apache-2.0
// First use only. Never open an installed image for writing. The compressed
// payload and its digest are in the same verified, read-only ROM partition.
#include <fcntl.h>
#include <linux/fs.h>
#include <openssl/sha.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <zstd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace {
constexpr char kTemp[] = ".root_part.mojito-install";
constexpr char kFinal[] = "root_part";
constexpr size_t kBlock = 128 * 1024;
constexpr uint64_t kReserve = 2ULL << 30;

struct File {
    int fd;
    ~File() { if (fd >= 0) close(fd); }
};

int error(int code, const char* msg) {
    fprintf(stderr, "mojito-install-linux: %s\n", msg);
    return code;
}

// A quota or delayed allocation can exhaust space between checks. Keep
// the same user-facing recovery advice as the initial storage check.
int storageError(const char* msg) {
    if (errno == ENOSPC || errno == EDQUOT) return error(14, "insufficient free storage");
    return error(13, msg);
}

bool writeAll(int fd, const char* p, size_t n) {
    while (n) {
        ssize_t r = write(fd, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r == 0) errno = EIO;
        if (r <= 0) return false;
        n -= r;
        p += r;
    }
    return true;
}

int checkSpace(int fd, uint64_t n) {
    struct statvfs info{};
    if (fstatvfs(fd, &info)) return storageError("cannot inspect free storage");
    if (uint64_t(info.f_bavail) * info.f_frsize < kReserve + n)
        return error(14, "insufficient free storage");
    return 0;
}

int install(const char* source, const char* dest) {
    File dir{open(dest, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    if (dir.fd < 0 || flock(dir.fd, LOCK_EX | LOCK_NB)) return error(10, "destination busy");
    struct stat st{};
    if (fstatat(dir.fd, kFinal, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        return S_ISREG(st.st_mode) && st.st_size > 0 ? 0 : error(11, "unexpected root_part");
    }
    if (errno != ENOENT) return error(11, "cannot inspect root_part");
    File stage{open(source, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    constexpr int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
    File input{openat(stage.fd, "root_part.zst", flags)};
    File sum{openat(stage.fd, "root_part.zst.sha256", flags)};
    char expected[66]{};
    if (input.fd < 0 || sum.fd < 0 || fstat(sum.fd, &st) || !S_ISREG(st.st_mode)
        || read(sum.fd, expected, sizeof(expected)) != 65 || expected[64] != '\n'
        || fstat(input.fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 16
        || st.st_size > (16LL << 30)) return error(12, "missing or invalid ROM payload");
    const size_t size = st.st_size;
    void* data = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, input.fd, 0);
    if (data == MAP_FAILED) return error(12, "cannot map ROM payload");
    struct Mapping {
        void* data;
        size_t size;
        ~Mapping() { munmap(data, size); }
    } mapping{data, size};
    const auto total = ZSTD_getFrameContentSize(data, size);
    if (total < (16ULL << 20) || total > (512ULL << 30) || total % 4096)
        return error(12, "invalid image size");
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(static_cast<const unsigned char*>(data), size, digest);
    char hex[65]{};
    for (size_t i = 0; i < sizeof(digest); ++i)
        snprintf(hex + 2*i, 3, "%02x", digest[i]);
    if (memcmp(expected, hex, 64)) return error(12, "ROM payload digest mismatch");

    // Recover a partial write after power loss. A lock on the stable parent
    // directory excludes another installer while the temporary inode changes.
    if (unlinkat(dir.fd, kTemp, 0) && errno != ENOENT) return storageError("cannot clear partial image");
    if (int rc = checkSpace(dir.fd, size)) return rc;
    File out{openat(dir.fd, kTemp, O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_RDWR, 0600)};
    if (out.fd < 0) return storageError("cannot create image");
    struct Cleanup {
        int dir;
        ~Cleanup() { if (dir >= 0) unlinkat(dir, kTemp, 0); }
    } cleanup{dir.fd};
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> ctx(ZSTD_createDCtx(), ZSTD_freeDCtx);
    if (!ctx || ZSTD_isError(ZSTD_DCtx_setParameter(ctx.get(), ZSTD_d_windowLogMax, 27)))
        return error(12, "cannot initialize decoder");
    std::vector<char> buffer(kBlock);
    static const char zeros[kBlock]{};
    ZSTD_inBuffer in{data, size, 0};
    uint64_t produced = 0, budget = 0;
    for (;;) {
        ZSTD_outBuffer block{buffer.data(), buffer.size(), 0};
        const size_t before = in.pos;
        size_t more = ZSTD_decompressStream(ctx.get(), &block, &in);
        if (ZSTD_isError(more) || (more && !block.pos && in.pos == before)
            || produced + block.pos > total) return error(12, "invalid compressed image");
        if (!memcmp(buffer.data(), zeros, block.pos)) {
            if (lseek(out.fd, block.pos, SEEK_CUR) < 0) return error(13, "sparse seek failed");
        } else {
            if (budget < block.pos) {
                budget = 64ULL << 20;
                if (int rc = checkSpace(dir.fd, budget)) return rc;
            }
            if (!writeAll(out.fd, buffer.data(), block.pos)) return storageError("image write failed");
            budget -= block.pos;
        }
        produced += block.pos;
        if (!more) break;
    }
    unsigned char magic[2]{};
    if (in.pos != size || produced != total || pread(out.fd, magic, 2, 1080) != 2
        || magic[0] != 0x53 || magic[1] != 0xef) return error(12, "incomplete or non-ext4 image");
    if (ftruncate(out.fd, total) || fsync(out.fd)) return storageError("cannot sync image");
    if (syscall(SYS_renameat2, dir.fd, kTemp, dir.fd, kFinal, RENAME_NOREPLACE))
        return storageError("cannot publish image");
    cleanup.dir = -1;
    return fsync(dir.fd) ? storageError("cannot sync directory") : 0;
}
}  // namespace

#ifdef MOJITO_INSTALLER_HOST_TEST
int main(int argc, char** argv) { return argc == 3 ? install(argv[1], argv[2]) : 2; }
#else
int main() { return install("/system_ext/share/mojito-linux", "/data/misc/mojito/linux"); }
#endif
