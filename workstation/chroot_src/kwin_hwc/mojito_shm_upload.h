// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "core/graphicsbuffer.h"
#include "platformsupport/scenes/opengl/basiceglsurfacetexture_wayland.h"

#include <QImage>
#include <QPointer>
#include <QSocketNotifier>
#include <QTimer>
#include <array>
#include <utility>
#include <vector>

namespace KWin
{
class FileDescriptor;
}

namespace mojito_hwc
{
// Move-only noexcept RAII pin for KWin::GraphicsBuffer*.
// KWin 6.3.6's core/graphicsbuffer.h has an upstream bug where
// GraphicsBufferRef(const GraphicsBufferRef &) calls m_buffer->unref()
// instead of ref(), and its move constructor is not noexcept — so storing
// GraphicsBufferRef in std::vector triggers the buggy copy constructor on
// reallocation (via std::move_if_noexcept), underflowing m_refCount negative
// and permanently leaking wl_buffer.release() events.
class SafeBufferPin
{
public:
    SafeBufferPin() noexcept = default;
    explicit SafeBufferPin(KWin::GraphicsBuffer *buffer) noexcept
        : m_buffer(buffer)
    {
        if (m_buffer) {
            m_buffer->ref();
        }
    }
    SafeBufferPin(const SafeBufferPin &) = delete;
    SafeBufferPin &operator=(const SafeBufferPin &) = delete;
    SafeBufferPin(SafeBufferPin &&other) noexcept
        : m_buffer(std::exchange(other.m_buffer, nullptr))
    {
    }
    SafeBufferPin &operator=(SafeBufferPin &&other) noexcept
    {
        if (this != &other) {
            reset();
            m_buffer = std::exchange(other.m_buffer, nullptr);
        }
        return *this;
    }
    SafeBufferPin &operator=(KWin::GraphicsBuffer *buffer) noexcept
    {
        if (m_buffer != buffer) {
            reset();
            m_buffer = buffer;
            if (m_buffer) {
                m_buffer->ref();
            }
        }
        return *this;
    }
    ~SafeBufferPin()
    {
        reset();
    }
    void reset() noexcept
    {
        if (m_buffer) {
            m_buffer->unref();
            m_buffer = nullptr;
        }
    }
    KWin::GraphicsBuffer *buffer() const noexcept { return m_buffer; }
    explicit operator bool() const noexcept { return m_buffer != nullptr; }

private:
    KWin::GraphicsBuffer *m_buffer = nullptr;
};

// Shared by all wl_shm surfaces of a compositor. Only used on KGSL Zink.
class ShmUpload
{
public:
    explicit ShmUpload(KWin::OpenGLBackend *backend);
    ~ShmUpload();
    ShmUpload(const ShmUpload &) = delete;
    ShmUpload &operator=(const ShmUpload &) = delete;
    bool upload(KWin::GLTexture &target, const QImage &image, const QRegion &damage, KWin::GraphicsBuffer *source);

    void retire(KWin::GraphicsBuffer *buffer, KWin::FileDescriptor &&fence);
    void deferRetire(KWin::GraphicsBuffer *buffer);
    void deferRetire(SafeBufferPin &&pin);
    void retireDeferred(const KWin::FileDescriptor &renderFence, bool alreadySynced = false);

private:
    struct Release {
        Release();
        QSocketNotifier signal{QSocketNotifier::Read};
        KWin::FileDescriptor fence;
        std::vector<SafeBufferPin> pins;
    };
    std::array<Release, 16> m_releases{};
    std::vector<SafeBufferPin> m_deferredPins;
    QTimer m_deferredFlushTimer;
    // The client owns this sealed memfd. Keep a separate mapping until
    // destruction of the wl_buffer, independently of GraphicsBufferView.
    struct Mapping {
        QPointer<KWin::GraphicsBuffer> source;
        QMetaObject::Connection cleanup;
        void *ptr = nullptr;
        size_t size = 0;
        uint32_t pbo = 0;
        void reset();
    };
    uint32_t unpack(KWin::GraphicsBuffer *source, const QImage &image);
    KWin::OpenGLBackend *const m_backend;
    // Bound pinning across all windows, including unfocused ones.
    std::array<Mapping, 4> m_imports{};
    bool m_canImport = false;
    uint32_t m_buffer = 0;
    uint8_t *m_map = nullptr;
    size_t m_cursor = 0;
};

class ShmSurfaceTexture final : public KWin::BasicEGLSurfaceTextureWayland
{
public:
    ShmSurfaceTexture(KWin::OpenGLBackend *backend, KWin::SurfacePixmap *pixmap, ShmUpload &upload);
    ~ShmSurfaceTexture() override;
    bool create() override;
    void update(const QRegion &region) override;

private:
    void unpin();
    struct Entry {
        QPointer<KWin::GraphicsBuffer> buffer;
        bool shared = false;
        std::shared_ptr<KWin::GLTexture> texture;
    };
    Entry *sharedBuffer(KWin::GraphicsBuffer *buffer);
    std::array<Entry, 4> m_bindings{};
    size_t m_next = 0;
    SafeBufferPin m_pin;
    ShmUpload &m_upload;
    QImage::Format m_format = QImage::Format_Invalid;
    bool m_isDmaBuf = false;
    bool m_isP010 = false;
    int m_dmabufPlanes = 0;
};
}
