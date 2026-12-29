// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace mojito_hwc
{

// A connecting probe could replace the attached viewer. Use bind itself
// as the exclusion check. Only the session launcher, after stopping the
// old service, may clear a pathname left behind by a crashed process.
class UnixListener
{
public:
    UnixListener() = default;
    UnixListener(const UnixListener &) = delete;
    UnixListener &operator=(const UnixListener &) = delete;
    ~UnixListener() { close(); }

    int fd() const { return m_fd; }

    bool start(const char *path, int backlog)
    {
        if (m_fd >= 0) {
            errno = EALREADY;
            return false;
        }
        if (!path || !path[0] || backlog <= 0) {
            errno = EINVAL;
            return false;
        }
        if (std::strlen(path) >= sizeof(m_address.sun_path)) {
            errno = ENAMETOOLONG;
            return false;
        }
        m_address = {};
        m_address.sun_family = AF_UNIX;
        std::strcpy(m_address.sun_path, path);
        m_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (m_fd < 0) {
            return false;
        }
        if (::bind(m_fd, reinterpret_cast<const sockaddr *>(&m_address), sizeof(m_address)) < 0) {
            return fail(errno);
        }
        // The socket fd is a sockfs inode. Record the *filesystem* inode
        // and compare it while the bound fd is still open on shutdown.
        if (::lstat(path, &m_node) < 0) {
            return fail(errno);
        }
        if (!S_ISSOCK(m_node.st_mode) || m_node.st_uid != ::geteuid()) {
            return fail(ESTALE);
        }
        m_owner = ::getpid();
        if (::listen(m_fd, backlog) < 0
            || ::fchmodat(AT_FDCWD, path, 0666, AT_SYMLINK_NOFOLLOW) < 0) {
            return fail(errno);
        }
        return true;
    }

    void close()
    {
        // A helper may clean up inherited objects before exec. It may
        // close its descriptor, but the parent still owns the pathname.
        if (m_owner == ::getpid()) {
            struct stat current{};
            if (::lstat(m_address.sun_path, &current) == 0 && S_ISSOCK(current.st_mode)
                && current.st_dev == m_node.st_dev && current.st_ino == m_node.st_ino) {
                ::unlink(m_address.sun_path);
            }
        }
        m_owner = -1;
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
    }

private:
    bool fail(int error)
    {
        close();
        errno = error;
        return false;
    }

    int m_fd = -1;
    pid_t m_owner = -1;
    sockaddr_un m_address{};
    struct stat m_node{};
};

} // namespace mojito_hwc
