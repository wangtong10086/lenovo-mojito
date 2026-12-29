// SPDX-License-Identifier: GPL-2.0-or-later
#include "mojito_shm_upload.h"

#include "core/graphicsbufferview.h"
#include "opengl/eglnativefence.h"
#include "opengl/gltexture.h"
#include "platformsupport/scenes/opengl/abstract_egl_backend.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <drm_fourcc.h>
#include <epoxy/gl.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mojito_hwc
{
// A single reusable unpack buffer fits up to a 5K 32-bit image (5120x2880x4 = 56.25 MiB).
// Submit 64-bit images in chunks. Both paths have the same pixel count limit.
static constexpr size_t capacity = 64u * 1024u * 1024u;

// Both import and upload use the same little-endian representation.
// The X variants force sampled alpha to one. The high precision formats
// are normalized integers, including wl_shm's ABGR16161616.
struct TransferLayout {
    uint32_t drm;
    GLenum gl;
    GLenum type;
    unsigned bytes;
    bool bgra;
};

static TransferLayout transferLayout(uint32_t format)
{
    switch (format) {
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XRGB8888:
        return {DRM_FORMAT_ABGR8888, GL_RGBA8, GL_UNSIGNED_BYTE, 4, true};
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_XBGR8888:
        return {DRM_FORMAT_ABGR8888, GL_RGBA8, GL_UNSIGNED_BYTE, 4, false};
    case DRM_FORMAT_ARGB2101010:
    case DRM_FORMAT_XRGB2101010:
        return {DRM_FORMAT_ABGR2101010, GL_RGB10_A2, GL_UNSIGNED_INT_2_10_10_10_REV, 4, true};
    case DRM_FORMAT_ABGR2101010:
    case DRM_FORMAT_XBGR2101010:
        return {DRM_FORMAT_ABGR2101010, GL_RGB10_A2, GL_UNSIGNED_INT_2_10_10_10_REV, 4, false};
    case DRM_FORMAT_ABGR16161616:
    case DRM_FORMAT_XBGR16161616:
        return {DRM_FORMAT_ABGR16161616, GL_RGBA16, GL_UNSIGNED_SHORT, 8, false};
    default:
        return {};
    }
}

ShmUpload::Release::Release()
{
    QObject::connect(&signal, &QSocketNotifier::activated, &signal, [this] {
        signal.setEnabled(false);
        fence.reset();
        pins.clear();
    });
}

void ShmUpload::retire(KWin::GraphicsBuffer *buffer, KWin::FileDescriptor &&fence)
{
    if (!buffer) {
        return;
    }
    // The client may start writing immediately on wl_buffer.release.
    // Defer that event on the compositor thread until the GPU has finished.
    if (fence.isValid()) {
        pollfd pfd{fence.get(), POLLIN, 0};
        if (::poll(&pfd, 1, 0) == 1 && (pfd.revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
            return;
        }
        for (auto &item : m_releases) {
            if (item.pins.empty()) {
                item.pins.emplace_back(buffer);
                item.fence = std::move(fence);
                item.signal.setSocket(item.fence.get());
                item.signal.setEnabled(true);
                return;
            }
        }
    }
    // No sync extension, or the compositor is too far ahead. Bound the
    // number of queued references even when the client keeps allocating.
    glFinish();
}

void ShmUpload::deferRetire(KWin::GraphicsBuffer *buffer)
{
    if (!buffer) {
        return;
    }
    deferRetire(SafeBufferPin(buffer));
}

void ShmUpload::deferRetire(SafeBufferPin &&pin)
{
    if (!pin) {
        return;
    }
    m_deferredPins.push_back(std::move(pin));
    if (m_deferredPins.size() >= 64) {
        if (m_backend) {
            m_backend->makeCurrent();
        }
        KWin::FileDescriptor emptyFence;
        retireDeferred(emptyFence, false);
        return;
    }
    if (!m_deferredFlushTimer.isActive()) {
        m_deferredFlushTimer.start();
    }
}

void ShmUpload::retireDeferred(const KWin::FileDescriptor &renderFence, bool alreadySynced)
{
    m_deferredFlushTimer.stop();
    if (m_deferredPins.empty()) {
        return;
    }
    std::vector<SafeBufferPin> batch;
    batch.swap(m_deferredPins);

    if (alreadySynced) {
        // CPU-SHM already synchronized synchronously via glReadPixels/glFinish.
        return;
    }
    KWin::FileDescriptor localFence;
    const KWin::FileDescriptor *fencePtr = &renderFence;
    if (!fencePtr->isValid() && m_backend && m_backend->eglDisplayObject()) {
        KWin::EGLNativeFence fallback(m_backend->eglDisplayObject());
        if (fallback.isValid()) {
            localFence = fallback.takeFileDescriptor();
            fencePtr = &localFence;
        }
    }
    if (!fencePtr->isValid()) {
        glFinish();
        return;
    }
    pollfd pfd{fencePtr->get(), POLLIN, 0};
    if (::poll(&pfd, 1, 0) == 1 && (pfd.revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
        return;
    }
    KWin::FileDescriptor dupFence = fencePtr->duplicate();
    if (dupFence.isValid()) {
        for (auto &item : m_releases) {
            if (item.pins.empty()) {
                item.pins = std::move(batch);
                item.fence = std::move(dupFence);
                item.signal.setSocket(item.fence.get());
                item.signal.setEnabled(true);
                return;
            }
        }
    }
    glFinish();
}

ShmUpload::ShmUpload(KWin::OpenGLBackend *backend)
    : m_backend(backend)
{
    m_deferredFlushTimer.setSingleShot(true);
    m_deferredFlushTimer.setInterval(0);
    QObject::connect(&m_deferredFlushTimer, &QTimer::timeout, &m_deferredFlushTimer, [this] {
        if (m_deferredPins.empty()) {
            return;
        }
        if (m_backend) {
            m_backend->makeCurrent();
        }
        KWin::FileDescriptor emptyFence;
        retireDeferred(emptyFence, false);
    });
    m_canImport = qEnvironmentVariableIntValue("MOJITO_PINNED_UPLOAD") == 1 &&
        epoxy_has_gl_extension("GL_AMD_pinned_memory");
    GLint previous = 0;
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &previous);
    glGenBuffers(1, &m_buffer);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, m_buffer);
    constexpr GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
    glBufferStorage(GL_PIXEL_UNPACK_BUFFER, capacity, nullptr, flags);
    m_map = static_cast<uint8_t *>(glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, capacity, flags));
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, previous);
    if (!m_map) {
        qWarning("MojitoHwc: persistent unpack map failed (%#x)", glGetError());
    }
}

ShmUpload::~ShmUpload()
{
    m_deferredFlushTimer.stop();
    bool busy = !m_deferredPins.empty();
    for (const auto &item : m_releases) {
        if (!item.pins.empty()) {
            busy = true;
            break;
        }
    }
    if (busy) {
        glFinish();
    }
    m_deferredPins.clear();
    for (auto &item : m_releases) {
        item.signal.setEnabled(false);
        item.fence.reset();
        item.pins.clear();
    }
    for (auto &item : m_imports) {
        item.reset();
    }
    glDeleteBuffers(1, &m_buffer);
}

void ShmUpload::Mapping::reset()
{
    if (pbo) {
        QObject::disconnect(cleanup);
        glDeleteBuffers(1, &pbo);
        munmap(ptr, size);
    }
    *this = Mapping{};
}

uint32_t ShmUpload::unpack(KWin::GraphicsBuffer *source, const QImage &image)
{
    if (!m_canImport || !source || image.sizeInBytes() < 4 * 1024 * 1024 ||
        uint64_t(image.sizeInBytes()) > capacity) {
        return 0;
    }

    Mapping *slot = nullptr;
    for (auto &item : m_imports) {
        if (item.source == source) {
            return item.pbo;
        }
        if (!item.source) {
            slot = &item;
        }
    }
    if (!slot) {
        return 0;
    }
    const auto *shm = source->shmAttributes();
    if (!shm || !shm->fd.isValid() || shm->offset || (shm->stride & (image.depth() == 64 ? 7 : 3)) ||
        shm->stride != image.bytesPerLine() || shm->size != image.size()) {
        return 0;
    }
    // Names restrict eligibility, they do not establish trust. Verify the
    // seal before checking the file size so it cannot shrink under the GPU.
    const int fd = shm->fd.get();
    char link[64], tag[64];
    std::snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    constexpr char prefix[] = "/memfd:xwayland-shared (deleted)";
    constexpr char direct[] = "/memfd:mojito-x11 (deleted)";
    constexpr char wayland[] = "/memfd:mojito-wl (deleted)";
    const auto n = ::readlink(link, tag, sizeof(tag));
    const bool wl = n == sizeof(wayland) - 1 && !std::memcmp(tag, wayland, sizeof(wayland) - 1);
    if (!wl && !(n == sizeof(prefix) - 1 && !std::memcmp(tag, prefix, sizeof(prefix) - 1)) &&
        !(n == sizeof(direct) - 1 && !std::memcmp(tag, direct, sizeof(direct) - 1))) {
        return 0;
    }
    slot->reset();
    slot->source = source;
    struct stat st {};
    const int seals = ::fcntl(fd, F_GET_SEALS);
    if (seals < 0 || !(seals & F_SEAL_SHRINK) || (wl && !(seals & F_SEAL_GROW)) ||
        ::fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < image.sizeInBytes() ||
        uint64_t(st.st_size) > capacity) {
        return 0;
    }
    const long page = ::sysconf(_SC_PAGESIZE);
    if (page <= 0) {
        return 0;
    }
    const size_t size = (size_t(image.sizeInBytes()) + page - 1) & ~(size_t(page) - 1);
    void *ptr = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        return 0;
    }
    GLuint pbo = 0;
    glGenBuffers(1, &pbo);
    glBindBuffer(GL_EXTERNAL_VIRTUAL_MEMORY_BUFFER_AMD, pbo);
    glBufferData(GL_EXTERNAL_VIRTUAL_MEMORY_BUFFER_AMD, size, ptr, GL_STREAM_DRAW);
    glBindBuffer(GL_EXTERNAL_VIRTUAL_MEMORY_BUFFER_AMD, 0);
    if (glGetError() != GL_NO_ERROR) {
        glDeleteBuffers(1, &pbo);
        ::munmap(ptr, size);
        qWarning("MojitoHwc: pinned unpack unavailable, keeping the copying path");
        m_canImport = false;
        return 0;
    }
    // retire() holds a reference until the DMA read is finished. A client
    // may destroy the buffer without ever submitting a replacement.
    slot->cleanup = QObject::connect(source, &QObject::destroyed, [slot, this]() {
        m_backend->makeCurrent();
        slot->reset();
    });
    slot->pbo = pbo;
    slot->ptr = ptr;
    slot->size = size;
    static unsigned logged = 0;
    const unsigned bit = wl ? 2 : 1;
    if (!(logged & bit)) {
        qInfo("MojitoHwc: imported %s transfer as a pinned unpack buffer", wl ? "Wayland" : "Xwayland");
        logged |= bit;
    }
    return pbo;
}

bool ShmUpload::upload(KWin::GLTexture &target, const QImage &image, const QRegion &damage,
                       KWin::GraphicsBuffer *source)
{
    const auto *shm = source ? source->shmAttributes() : nullptr;
    const auto layout = shm ? transferLayout(shm->format) : TransferLayout{};
    const size_t bytes = layout.bytes;
    if (!m_map || !bytes || layout.gl != target.internalFormat()
        || image.depth() != int(bytes * 8) || image.size() != target.size()
        || size_t(image.width()) * bytes > capacity) {
        return false;
    }
    QRegion rects = damage.intersected(image.rect());
    if (rects.isEmpty()) {
        return true;
    }
    if (rects.rectCount() > 16) {
        rects = rects.boundingRect();
    }
    size_t required = 0;
    for (const QRect &r : rects) {
        required += size_t(r.width()) * r.height() * bytes;
    }
    if (required > (capacity / 4) * bytes) {
        return false;
    }
    const auto pbo = unpack(source, image);
    if (!pbo && m_cursor + required > capacity) {
        // A wl_shm commit can arrive before the previous upload is consumed.
        // Recycle only after the last GPU read of this buffer has finished.
        glFinish();
        m_cursor = 0;
    }
    GLint previous = 0, align = 0, row = 0, skipX = 0, skipY = 0;
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &previous);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &align);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &row);
    glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skipX);
    glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skipY);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, pbo ? image.bytesPerLine() / int(bytes) : 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo ? pbo : m_buffer);
    target.bind();
    for (const QRect &r : rects) {
        if (pbo) {
            const size_t offset = size_t(r.y()) * image.bytesPerLine() + size_t(r.x()) * bytes;
            glTexSubImage2D(GL_TEXTURE_2D, 0, r.x(), r.y(), r.width(), r.height(),
                            GL_RGBA, layout.type, reinterpret_cast<void *>(offset));
            continue;
        }
        // A full image with 16 bits per channel can exceed the fixed PBO.
        // Submit whole rows and reuse storage only after GPU completion.
        const size_t width = size_t(r.width()) * bytes;
        for (int y = r.y(); y <= r.bottom();) {
            if (m_cursor + width > capacity) {
                glFinish();
                m_cursor = 0;
            }
            const int rows = std::min(r.bottom() - y + 1, int((capacity - m_cursor) / width));
            uint8_t *dst = m_map + m_cursor;
            if (width == static_cast<size_t>(image.bytesPerLine())) {
                std::memcpy(dst, image.constScanLine(y), width * rows);
            } else {
                for (int k = 0; k < rows; ++k) {
                    std::memcpy(dst + width * k, image.constScanLine(y + k) + bytes * r.x(), width);
                }
            }
            glTexSubImage2D(GL_TEXTURE_2D, 0, r.x(), y, r.width(), rows,
                            GL_RGBA, layout.type, reinterpret_cast<void *>(m_cursor));
            m_cursor += width * rows;
            y += rows;
        }
    }
    target.unbind();
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, previous);
    glPixelStorei(GL_UNPACK_ALIGNMENT, align);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, row);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, skipX);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, skipY);
    const GLenum error = glGetError();
    if (pbo) {
        // A wl_shm client may immediately overwrite the source on release.
        // Batch release onto the single frame-end GPU fence instead of
        // issuing an extra glFlush/vkQueueSubmit per damaged surface.
        deferRetire(source);
    }
    if (error != GL_NO_ERROR) {
        qWarning("MojitoHwc: wl_shm upload failed (%#x), reverting to KWin upload", error);
        m_map = nullptr;
        return false;
    }
    return true;
}

ShmSurfaceTexture::ShmSurfaceTexture(KWin::OpenGLBackend *backend, KWin::SurfacePixmap *pixmap, ShmUpload &upload)
    : BasicEGLSurfaceTextureWayland(backend, pixmap)
    , m_upload(upload)
{
}

ShmSurfaceTexture::~ShmSurfaceTexture()
{
    unpin();
}

void ShmSurfaceTexture::unpin()
{
    if (m_pin) {
        m_upload.deferRetire(std::move(m_pin));
    }
}

// The normal Wayland buffers are memfds. Only our private Mesa WSI opts in
// to sharing its linear transfer buffer, with one full image per DMA-BUF.
static bool isSharedTransfer(int fd)
{
    char link[64];
    char tag[64];
    std::snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    constexpr char name[] = "/dmabuf:mojito-wsi";
    return ::readlink(link, tag, sizeof(tag)) == sizeof(name) - 1 &&
        std::memcmp(tag, name, sizeof(name) - 1) == 0;
}

// Only used when a tagged DMA-BUF needs the CPU fallback. Ordinary wl_shm
// is never passed to DMA_BUF_IOCTL_SYNC.
class ScopedRead
{
public:
    explicit ScopedRead(int fd)
        : m_fd(fd)
        , m_ready(fd < 0 || sync(DMA_BUF_SYNC_START))
    {
    }
    ScopedRead(const ScopedRead &) = delete;
    ScopedRead &operator=(const ScopedRead &) = delete;
    ~ScopedRead()
    {
        if (m_fd >= 0 && m_ready) {
            sync(DMA_BUF_SYNC_END);
        }
    }
    bool valid() const { return m_ready; }

private:
    bool sync(uint64_t flags) const
    {
        dma_buf_sync access{flags | DMA_BUF_SYNC_READ};
        int result;
        do {
            result = ::ioctl(m_fd, DMA_BUF_IOCTL_SYNC, &access);
        } while (result < 0 && (errno == EINTR || errno == EAGAIN));
        return result == 0;
    }

    const int m_fd;
    const bool m_ready;
};

ShmSurfaceTexture::Entry *ShmSurfaceTexture::sharedBuffer(KWin::GraphicsBuffer *buffer)
{
    const auto *shm = buffer ? buffer->shmAttributes() : nullptr;
    if (!shm || !shm->fd.isValid()) {
        return nullptr;
    }
    // Cache by wl_buffer lifetime, never by numerical fd. Remember ordinary
    // buffers as well, so they incur no per-frame readlink or fstat.
    Entry *found = nullptr;
    Entry *unused = nullptr;
    for (auto &entry : m_bindings) {
        if (!entry.buffer) {
            entry.texture.reset();
            unused = &entry;
        } else if (entry.buffer == buffer) {
            found = &entry;
        }
    }
    if (found) {
        return found->shared ? found : nullptr;
    }
    if (!unused) {
        unused = &m_bindings[m_next];
        m_next = (m_next + 1) % m_bindings.size();
    }
    *unused = Entry{buffer, isSharedTransfer(shm->fd.get()), {}};
    if (!unused->shared) {
        return nullptr;
    }

    const auto layout = transferLayout(shm->format);
    const uint32_t bytes = layout.bytes;
    if (!bytes || shm->offset || shm->size.isEmpty() ||
        shm->stride < int64_t(shm->size.width()) * bytes || (shm->stride & 63)) {
        return unused;
    }
    const uint64_t rows = (uint64_t(shm->size.height()) + 3) & ~uint64_t(3);
    struct stat st {};
    if (::fstat(shm->fd.get(), &st) || st.st_size <= 0 ||
        rows * shm->stride > uint64_t(st.st_size) || rows * shm->stride > (capacity / 4) * bytes) {
        return unused;
    }
    KWin::DmaBufAttributes attrs;
    attrs.planeCount = 1;
    attrs.width = shm->size.width();
    attrs.height = shm->size.height();
    attrs.pitch[0] = shm->stride;
    attrs.offset[0] = 0;
    attrs.modifier = DRM_FORMAT_MOD_LINEAR;
    attrs.format = layout.drm;
    attrs.fd[0] = shm->fd.duplicate();
    if (!attrs.fd[0].isValid()) {
        return unused;
    }
    auto tex = backend()->importDmaBufAsTexture(attrs);
    if (!tex) {
        return unused;
    }
    tex->setFilter(GL_LINEAR);
    tex->setWrapMode(GL_CLAMP_TO_EDGE);
    tex->setContentTransform(KWin::OutputTransform::FlipY);
    tex->bind();
    tex->setSwizzle(layout.bgra ? GL_BLUE : GL_RED, GL_GREEN, layout.bgra ? GL_RED : GL_BLUE,
                    buffer->hasAlphaChannel() ? GL_ALPHA : GL_ONE);
    tex->unbind();
    if (glGetError() == GL_NO_ERROR) {
        unused->texture = std::move(tex);
        // Log once per transfer layout in this compositor session.
        static uint32_t logged = 0;
        const uint32_t bit = bytes == 8 ? 4 : (layout.drm == DRM_FORMAT_ABGR2101010 ? 2 : 1);
        if (!(logged & bit)) {
            qInfo("MojitoHwc: imported shared Wayland transfer as a GL texture (fmt=%08x)", layout.drm);
            logged |= bit;
        }
    }
    return unused;
}

bool ShmSurfaceTexture::create()
{
    unpin();
    m_format = QImage::Format_Invalid;
    m_isDmaBuf = false;
    m_isP010 = false;
    m_dmabufPlanes = 0;
    auto *buffer = m_pixmap->buffer();
    if (buffer && buffer->dmabufAttributes()) {
        const auto *attrs = buffer->dmabufAttributes();
        // The plane count can change at the same geometry. Do not let
        // updateDmabufTexture reuse a two-plane binding for RGB or vice versa.
        if (attrs->format == DRM_FORMAT_P010) {
            // KWin 6.3 knows NV12. For P010, sample the high ten bits of
            // each normalized 16-bit component with the same Y/UV shader.
            QList<std::shared_ptr<KWin::GLTexture>> planes;
            for (int p = 0; p < 2; ++p) {
                const auto size = buffer->size() / (1 << p);
                const auto format = p ? DRM_FORMAT_GR1616 : DRM_FORMAT_R16;
                auto image = backend()->importBufferAsImage(buffer, p, format, size);
                auto tex = std::make_shared<KWin::GLTexture>(GL_TEXTURE_2D);
                tex->setSize(size);
                if (image == EGL_NO_IMAGE_KHR || !tex->create()) {
                    return false;
                }
                tex->setWrapMode(GL_CLAMP_TO_EDGE);
                tex->setFilter(GL_LINEAR);
                tex->setContentTransform(KWin::OutputTransform::FlipY);
                tex->bind();
                glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
                tex->unbind();
                if (glGetError() != GL_NO_ERROR) {
                    return false;
                }
                planes.append(std::move(tex));
            }
            m_texture = KWin::OpenGLSurfaceContents(planes);
            m_isP010 = true;
        } else if (!BasicEGLSurfaceTextureWayland::create()) {
            return false;
        }
        m_isDmaBuf = true;
        m_dmabufPlanes = attrs->planeCount;
        m_pin = buffer;
        return true;
    }
    auto *entry = sharedBuffer(buffer);
    if (entry && entry->texture) {
        m_pin = buffer;
        m_texture = KWin::OpenGLSurfaceContents(entry->texture);
        return true;
    }
    ScopedRead read(entry ? buffer->shmAttributes()->fd.get() : -1);
    if (!read.valid()) {
        return false;
    }
    if (buffer && buffer->shmAttributes()) {
        const KWin::GraphicsBufferView view(buffer);
        if (!view.isNull()) {
            const auto &image = *view.image();
            const auto f = image.format();
            const auto layout = transferLayout(buffer->shmAttributes()->format);
            if (layout.bytes && size_t(image.width()) * image.height() <= capacity / 4) {
                std::shared_ptr<KWin::GLTexture> tex = KWin::GLTexture::allocate(layout.gl, image.size());
                if (tex) {
                    tex->setFilter(GL_LINEAR);
                    tex->setWrapMode(GL_CLAMP_TO_EDGE);
                    tex->setContentTransform(KWin::OutputTransform::FlipY);
                    tex->bind();
                    // Copy bytes unchanged, including row padding removal.
                    // Sampling handles Qt's little-endian BGRA and unused X.
                    tex->setSwizzle(layout.bgra ? GL_BLUE : GL_RED, GL_GREEN, layout.bgra ? GL_RED : GL_BLUE,
                                    image.hasAlphaChannel() ? GL_ALPHA : GL_ONE);
                    tex->unbind();
                    if (m_upload.upload(*tex, image, image.rect(), buffer)) {
                        m_texture = KWin::OpenGLSurfaceContents(tex);
                        m_format = f;
                        return true;
                    }
                }
            }
        }
    }
    return BasicEGLSurfaceTextureWayland::create();
}

void ShmSurfaceTexture::update(const QRegion &region)
{
    auto *buffer = m_pixmap->buffer();
    const auto *dmabuf = buffer ? buffer->dmabufAttributes() : nullptr;
    // Fast path for non-P010 DMA-BUF surfaces with unchanged plane count:
    // reuse cached EGLImage/GLTexture via BasicEGLSurfaceTextureWayland::update()
    // and defer previous-buffer release to the single frame-end GPU fence.
    if (dmabuf && dmabuf->format != DRM_FORMAT_P010 && m_isDmaBuf && !m_isP010
        && dmabuf->planeCount == m_dmabufPlanes) {
        if (m_pin && m_pin.buffer() != buffer) {
            unpin();
        }
        BasicEGLSurfaceTextureWayland::update(region);
        if (m_texture.isValid()) {
            m_pin = buffer;
            return;
        }
        m_texture.reset();
        create();
        return;
    }
    // The previous import needs to be retired even on a switch back to
    // ordinary wl_shm. create() reuses the cached image when possible.
    if (m_pin || dmabuf) {
        m_texture.reset();
        create();
        return;
    }
    auto *entry = sharedBuffer(buffer);
    if (entry && entry->texture) {
        m_pin = buffer;
        m_texture = KWin::OpenGLSurfaceContents(entry->texture);
        m_format = QImage::Format_Invalid;
        return;
    }
    {
        ScopedRead read(entry ? buffer->shmAttributes()->fd.get() : -1);
        if (!read.valid()) {
            return;
        }
        if (m_format == QImage::Format_Invalid) {
            BasicEGLSurfaceTextureWayland::update(region);
            return;
        }
        if (buffer && buffer->shmAttributes() && m_texture.isValid()) {
            const KWin::GraphicsBufferView view(buffer);
            if (!view.isNull() && view.image()->format() == m_format
                && m_upload.upload(*m_texture.planes.front(), *view.image(), region, buffer)) {
                return;
            }
        }
    }
    // Size, format or storage type changed. Rebuild from the complete buffer
    // so no previous channel swizzle or partial image can leak across modes.
    m_texture.reset();
    create();
}
}
