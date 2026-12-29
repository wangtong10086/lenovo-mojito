// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QByteArray>
#include <QSocketNotifier>
#include <QTimer>

#include <cerrno>
#include <fcntl.h>
#include <functional>
#include <unistd.h>

namespace mojito_hwc
{

constexpr qsizetype kMaxClipboardBytes = 1024 * 1024;

// An offered fd belongs to a single transfer. Do not make an application's
// sending end nonblocking. A slow peer must never stall the compositor.
class ClipboardPipe final : public QObject
{
public:
    using Complete = std::function<void(QByteArray)>;

    static ClipboardPipe *readOffer(int fd, Complete done, QObject *parent)
    {
        return new ClipboardPipe(fd, {}, std::move(done), parent);
    }

    static void writeOffer(int fd, const QByteArray &payload, QObject *parent)
    {
        auto *job = new ClipboardPipe(fd, payload, {}, parent);
        // Handle small pastes and regular files without an event loop turn.
        job->pump();
    }

    ~ClipboardPipe() override { closePipe(); }

    void cancel()
    {
        closePipe();
        deleteLater();
    }

private:
    ClipboardPipe(int fd, QByteArray data, Complete done, QObject *parent)
        : QObject(parent)
        , m_fd(fd)
        , m_data(std::move(data))
        , m_done(std::move(done))
        , m_ready(fd, m_done ? QSocketNotifier::Read : QSocketNotifier::Write, this)
    {
        const int flags = ::fcntl(fd, F_GETFL);
        if (flags == -1 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
            cancel();
            return;
        }
        connect(&m_ready, &QSocketNotifier::activated, this, &ClipboardPipe::pump);
        m_timer.setSingleShot(true);
        connect(&m_timer, &QTimer::timeout, this, &ClipboardPipe::cancel);
        m_timer.start(2000);
    }

    void closePipe()
    {
        if (m_fd < 0) return;
        m_ready.setEnabled(false);
        m_timer.stop();
        ::close(m_fd);
        m_fd = -1;
    }

    void pump()
    {
        char buf[8192];
        // Bound each activation so a large selection can share a frame with input.
        for (int i = 0; i < 8 && m_fd >= 0; ++i) {
            if (!m_done && m_offset == m_data.size()) return cancel();
            const ssize_t n = m_done
                ? ::read(m_fd, buf, sizeof(buf))
                : ::write(m_fd, m_data.constData() + m_offset, m_data.size() - m_offset);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                return cancel();
            }
            if (n == 0) {
                cancel();
                if (m_done && m_data.isValidUtf8()) {
                    auto complete = std::move(m_done);
                    complete(std::move(m_data));
                }
                return;
            }
            if (m_done) {
                // Even exactly 1 MiB needs a following EOF to prove completeness.
                if (n > kMaxClipboardBytes - m_data.size()) return cancel();
                m_data.append(buf, n);
            } else {
                m_offset += n;
                if (m_offset == m_data.size()) return cancel();
            }
        }
    }

    int m_fd;
    qsizetype m_offset = 0;
    QByteArray m_data;
    Complete m_done;
    QSocketNotifier m_ready;
    QTimer m_timer;
};

} // namespace mojito_hwc
