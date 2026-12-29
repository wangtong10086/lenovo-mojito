#include "mojito_hwc_egl_backend.h"

#include "mojito_hwc_backend.h"
#include "mojito_hwc_output.h"
#include "mojito_resume_pacing.h"
#include "mojito_shm_upload.h"

#include "compositor.h"
#include "core/colorpipeline.h"
#include "core/colorspace.h"
#include "core/drmdevice.h"
#include "core/graphicsbuffer.h"
#include "core/output.h"
#include "core/renderbackend.h"
#include "core/renderloop.h"
#include "core/syncobjtimeline.h"
#include "cursor.h"
#include "effect/effecthandler.h"
#include "main.h"
#include "opengl/eglcontext.h"
#include "opengl/egldisplay.h"
#include "opengl/eglnativefence.h"
#include "opengl/glframebuffer.h"
#include "opengl/gltexture.h"
#include "opengl/glutils.h"
#include "platformsupport/scenes/opengl/basiceglsurfacetexture_wayland.h"
#include "scene/decorationitem.h"
#include "scene/shadowitem.h"
#include "scene/surfaceitem_wayland.h"
#include "scene/windowitem.h"
#include "scene/workspacescene.h"
#include "wayland/linuxdmabufv1clientbuffer.h"
#include "wayland/surface.h"
#include "wayland_server.h"
#include "window.h"
#include "workspace.h"

#include <QMetaObject>
#include <QSocketNotifier>

#include <drm_fourcc.h>
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <utility>
#include <vector>

#ifndef DRM_FORMAT_MOD_QCOM_COMPRESSED
#define DRM_FORMAT_MOD_QCOM_COMPRESSED 0x0500000000000001ULL
#endif

#ifndef DRM_FORMAT_P010
#define DRM_FORMAT_P010 fourcc_code('P', '0', '1', '0')
#endif

#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif

#ifndef EGL_SYNC_NATIVE_FENCE_ANDROID
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#endif

#ifndef EGL_SYNC_NATIVE_FENCE_FD_ANDROID
#define EGL_SYNC_NATIVE_FENCE_FD_ANDROID 0x3145
#endif

namespace mojito_hwc {

static_assert(kQcomCompressed == DRM_FORMAT_MOD_QCOM_COMPRESSED);
static bool kgslImportLayout(const KWin::DmaBufAttributes &a);

// Client-pointer glReadPixels on Zink can allocate a full-size staging image
// for each call, even for a cursor-sized damage rect. A single pack buffer is
// sufficient since the destination of the CPU copy is owned by each SHM slot.
class ShmPackBuffer
{
public:
    explicit ShmPackBuffer(size_t bytes)
        : m_bytes(bytes)
    {
        GLint previous = 0;
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &previous);
        glGenBuffers(1, &m_buffer);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, m_buffer);
        constexpr GLbitfield flags = GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
        glBufferStorage(GL_PIXEL_PACK_BUFFER, bytes, nullptr, flags | GL_CLIENT_STORAGE_BIT);
        m_map = static_cast<const uint8_t *>(glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, bytes, flags));
        glBindBuffer(GL_PIXEL_PACK_BUFFER, previous);
        if (m_map) {
            qInfo("MojitoHwc: mapped persistent pixel pack buffer (%zu bytes)", bytes);
        } else {
            qWarning("MojitoHwc: persistent pixel pack mapping failed (%#x)", glGetError());
        }
    }

    ~ShmPackBuffer()
    {
        glDeleteBuffers(1, &m_buffer);
    }

    bool read(const std::vector<QRect> &rects, void *dst, size_t bytes, uint32_t stride)
    {
        if (!m_map || bytes > m_bytes) {
            return false;
        }
        auto offset = [stride](const QRect &r) {
            return static_cast<size_t>(r.y()) * stride + r.x() * 4u;
        };
        glBindBuffer(GL_PIXEL_PACK_BUFFER, m_buffer);
        for (const auto &r : rects) {
            glReadPixels(r.x(), r.y(), r.width(), r.height(), GL_RGBA, GL_UNSIGNED_BYTE,
                         reinterpret_cast<void *>(offset(r)));
        }
        // Coherent mappings still need completion. Wait once after all the
        // rectangles, not once per rectangle or on an Android release fence.
        glMemoryBarrier(GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT);
        glFinish();
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        const auto error = glGetError();
        if (error != GL_NO_ERROR) {
            qWarning("MojitoHwc: pixel pack read failed (%#x), reverting to client memory", error);
            m_map = nullptr;
            return false;
        }
        for (const auto &r : rects) {
            const size_t row = 4u * r.width();
            const auto *src = m_map + offset(r);
            auto *out = static_cast<uint8_t *>(dst) + offset(r);
            if (row == stride) {
                std::memcpy(out, src, row * r.height());
            } else {
                for (int y = 0; y < r.height(); ++y) {
                    const size_t pos = static_cast<size_t>(y) * stride;
                    std::memcpy(out + pos, src + pos, row);
                }
            }
        }
        return true;
    }

private:
    GLuint m_buffer = 0;
    const uint8_t *m_map = nullptr;
    const size_t m_bytes;
};

namespace {

constexpr size_t kMaxDirectScanoutCache = 30;
constexpr uint32_t kMaxDirectBufInFlightPerEntry = 4;

void readbackFramebufferRegionToShm(KWin::GLFramebuffer *fbo,
                                    void *shmPtr,
                                    size_t shmSize,
                                    uint32_t strideBytes,
                                    const QSize &fbSize,
                                    const QRegion &damageRegion,
                                    const QRect &fallbackBounds,
                                    ShmPackBuffer *packBuffer = nullptr)
{
    if (!fbo || !shmPtr || strideBytes < static_cast<uint32_t>(fbSize.width()) * 4u
        || (strideBytes % 4u) != 0u || fbSize.width() <= 0 || fbSize.height() <= 0
        || static_cast<size_t>(fbSize.height()) * strideBytes > shmSize) {
        return;
    }
    const QRect fullRect(QPoint(0, 0), fbSize);
    std::vector<QRect> rects;
    if (!damageRegion.isEmpty() && damageRegion.rectCount() <= 16) {
        uint64_t rectArea = 0;
        for (const QRect &r : damageRegion) {
            const QRect clipped = r.intersected(fullRect);
            if (!clipped.isEmpty()) {
                rectArea += static_cast<uint64_t>(clipped.width()) * static_cast<uint64_t>(clipped.height());
                rects.push_back(clipped);
            }
        }
        const QRect bounds = damageRegion.boundingRect().intersected(fullRect);
        const uint64_t boundArea = static_cast<uint64_t>(std::max(0, bounds.width()))
            * static_cast<uint64_t>(std::max(0, bounds.height()));
        if (rects.size() > 1 && boundArea > 0 && rectArea * 4u >= boundArea * 3u) {
            rects.clear();
            rects.push_back(bounds);
        }
    }
    if (rects.empty()) {
        const QRect readRect = fallbackBounds.isEmpty() ? fullRect : fallbackBounds.intersected(fullRect);
        if (readRect.isEmpty()) {
            return;
        }
        rects.push_back(readRect);
    }

    const bool manualFlipY = (qEnvironmentVariableIntValue("MOJITO_SHM_FLIP_Y") != 0);
    KWin::GLFramebuffer::pushFramebuffer(fbo);
    GLint prevAlign = 4;
    GLint prevRowLen = 0;
    GLint prevPack = 0;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prevPack);
    if (prevPack) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    glGetIntegerv(GL_PACK_ALIGNMENT, &prevAlign);
    glGetIntegerv(GL_PACK_ROW_LENGTH, &prevRowLen);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);

    if (!manualFlipY) {
        glPixelStorei(GL_PACK_ROW_LENGTH, static_cast<GLint>(strideBytes / 4u));
        if (packBuffer && packBuffer->read(rects, shmPtr, shmSize, strideBytes)) {
            rects.clear();
        }
        for (const QRect &readRect : rects) {
            const size_t requiredBytes = static_cast<size_t>(readRect.bottom() + 1) * strideBytes;
            if (requiredBytes > shmSize) {
                continue;
            }
            auto *dst = static_cast<uint8_t *>(shmPtr)
                + static_cast<size_t>(readRect.y()) * strideBytes
                + static_cast<size_t>(readRect.x()) * 4u;
            glReadPixels(readRect.x(), readRect.y(), readRect.width(), readRect.height(),
                         GL_RGBA, GL_UNSIGNED_BYTE, dst);
        }
    } else {
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        std::vector<uint8_t> tmp;
        for (const QRect &readRect : rects) {
            const size_t requiredBytes = static_cast<size_t>(readRect.bottom() + 1) * strideBytes;
            if (requiredBytes > shmSize) {
                continue;
            }
            const size_t rowBytes = static_cast<size_t>(readRect.width()) * 4u;
            tmp.resize(rowBytes * static_cast<size_t>(readRect.height()));
            const int glY = fbSize.height() - (readRect.y() + readRect.height());
            glReadPixels(readRect.x(), glY, readRect.width(), readRect.height(),
                         GL_RGBA, GL_UNSIGNED_BYTE, tmp.data());
            for (int r = 0; r < readRect.height(); ++r) {
                const int srcRow = readRect.height() - 1 - r;
                auto *dstRow = static_cast<uint8_t *>(shmPtr)
                    + static_cast<size_t>(readRect.y() + r) * strideBytes
                    + static_cast<size_t>(readRect.x()) * 4u;
                std::memcpy(dstRow, tmp.data() + static_cast<size_t>(srcRow) * rowBytes, rowBytes);
            }
        }
    }

    glPixelStorei(GL_PACK_ROW_LENGTH, prevRowLen);
    glPixelStorei(GL_PACK_ALIGNMENT, prevAlign);
    if (prevPack) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, prevPack);
    }
    KWin::GLFramebuffer::popFramebuffer();
}

void readbackFramebufferToShm(KWin::GLFramebuffer *fbo,
                              void *shmPtr,
                              size_t shmSize,
                              uint32_t strideBytes,
                              const QSize &fbSize,
                              const QRect &damageRect)
{
    readbackFramebufferRegionToShm(fbo, shmPtr, shmSize, strideBytes, fbSize,
                                   damageRect.isEmpty() ? QRegion() : QRegion(damageRect),
                                   damageRect);
}

std::chrono::nanoseconds steadyNowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
}

bool isVideoDrmFormat(uint32_t format)
{
    switch (format) {
    case DRM_FORMAT_NV12:
    case DRM_FORMAT_NV21:
    case DRM_FORMAT_P010:
    case DRM_FORMAT_YUV420:
    case DRM_FORMAT_YVU420:
    case DRM_FORMAT_YUYV:
    case DRM_FORMAT_UYVY:
        return true;
    default:
        return false;
    }
}

bool isStaticShellWindow(const KWin::Window *window)
{
    return window && (window->isDock() || window->isDesktop());
}

bool isDirectScanoutFormatAllowed(uint32_t format, uint64_t modifier)
{
    if (modifier == DRM_FORMAT_MOD_QCOM_COMPRESSED) {
        return format == DRM_FORMAT_XBGR8888 || format == DRM_FORMAT_ABGR8888;
    }
    if (modifier == DRM_FORMAT_MOD_LINEAR) {
        return format == DRM_FORMAT_XBGR8888 || format == DRM_FORMAT_ABGR8888
            || format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_ARGB8888;
    }
    return false;
}

bool regionActuallyContains(const QRegion &region, const QRect &rect)
{
    return !rect.isEmpty() && (region & rect) == rect;
}

// Intercept epoxy_eglDupNativeFenceFDANDROID between doBeginFrame() and doEndFrame() so we
// reuse the exact sync_file FD already flushed by KWin::ItemRendererOpenGL::endFrame() instead
// of issuing a redundant second eglCreateSyncKHR + glFlush + vkQueueSubmit + kgsl_ioctl per frame.
using DupNativeFenceFn = EGLint (EPOXY_CALLSPEC *)(EGLDisplay, EGLSyncKHR);
DupNativeFenceFn g_realDupNativeFenceFd = nullptr;
bool g_captureNextNativeFence = false;
EGLDisplay g_captureDisplay = EGL_NO_DISPLAY;
int g_capturedFenceFd = -1;

EGLint EPOXY_CALLSPEC hookedDupNativeFenceFd(EGLDisplay dpy, EGLSyncKHR sync)
{
    const EGLint fd = g_realDupNativeFenceFd ? g_realDupNativeFenceFd(dpy, sync) : -1;
    if (g_captureNextNativeFence && fd >= 0
        && (g_captureDisplay == EGL_NO_DISPLAY || dpy == g_captureDisplay)) {
        const int dupFd = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (dupFd >= 0) {
            if (g_capturedFenceFd >= 0) {
                ::close(g_capturedFenceFd);
            }
            g_capturedFenceFd = dupFd;
        }
    }
    return fd;
}

void installNativeFenceHook()
{
    if (!g_realDupNativeFenceFd) {
        auto resolved = reinterpret_cast<DupNativeFenceFn>(
            eglGetProcAddress("eglDupNativeFenceFDANDROID"));
        if (!resolved || resolved == &hookedDupNativeFenceFd) {
            return;
        }
        g_realDupNativeFenceFd = resolved;
    }
    if (epoxy_eglDupNativeFenceFDANDROID != &hookedDupNativeFenceFd) {
        epoxy_eglDupNativeFenceFDANDROID = &hookedDupNativeFenceFd;
    }
}

void beginNativeFenceCapture(EGLDisplay dpy)
{
    installNativeFenceHook();
    if (g_capturedFenceFd >= 0) {
        ::close(g_capturedFenceFd);
        g_capturedFenceFd = -1;
    }
    g_captureDisplay = dpy;
    g_captureNextNativeFence = true;
}

KWin::FileDescriptor takeCapturedNativeFence()
{
    g_captureNextNativeFence = false;
    g_captureDisplay = EGL_NO_DISPLAY;
    return KWin::FileDescriptor(std::exchange(g_capturedFenceFd, -1));
}

struct MultiPlaneCandidate {
    KWin::SurfaceItem *surfaceItem = nullptr;
    KWin::GraphicsBuffer *buffer = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    uint32_t pitch = 0;
    uint32_t offset = 0;
    uint64_t modifier = 0;
    int dmabufFd = -1;
    QRectF srcBox;
    QRect srcRect;
    QRect dstRect;
    bool opaque = false;
    float alpha = 1.0f;
};

bool surfaceSubtreeHasVideoSignal(KWin::SurfaceItem *item)
{
    if (!item || !item->isVisible()) {
        return false;
    }
    if (item->contentType() == KWin::ContentType::Video) {
        return true;
    }
    if (auto *waylandSi = qobject_cast<KWin::SurfaceItemWayland *>(item); waylandSi && waylandSi->surface()) {
        if (KWin::GraphicsBuffer *buf = waylandSi->surface()->buffer()) {
            if (const KWin::DmaBufAttributes *attrs = buf->dmabufAttributes(); attrs && isVideoDrmFormat(attrs->format)) {
                return true;
            }
        }
    }
    const QList<KWin::Item *> children = item->childItems();
    for (KWin::Item *child : children) {
        if (auto *childSurf = qobject_cast<KWin::SurfaceItem *>(child)) {
            if (surfaceSubtreeHasVideoSignal(childSurf)) {
                return true;
            }
        }
    }
    return false;
}

bool collectSubtreeCandidates(KWin::SurfaceItem *item,
                              KWin::Window *window,
                              KWin::Output *output,
                              const QRect &fullPhysRect,
                              bool allowStaticShellEffects,
                              std::vector<MultiPlaneCandidate> &topToBottom,
                              QRegion &occludedLogical,
                              QRegion &occludedPhys,
                              uint32_t &rejectMask,
                              bool &sawVideoSurface)
{
    if (!item || !item->isVisible()) {
        return true;
    }
    if (item->contentType() == KWin::ContentType::Video) {
        sawVideoSurface = true;
    }
    const QList<KWin::Item *> children = item->sortedChildItems();
    auto it = children.rbegin();
    for (; it != children.rend(); ++it) {
        KWin::Item *child = *it;
        if (child->z() < 0) {
            break;
        }
        if (child->isVisible()) {
            const QRect childRect = child->mapToScene(child->boundingRect()).toAlignedRect();
            if (!regionActuallyContains(occludedLogical, childRect)) {
                auto *childSurf = qobject_cast<KWin::SurfaceItem *>(child);
                if (!childSurf || !collectSubtreeCandidates(childSurf, window, output, fullPhysRect, allowStaticShellEffects, topToBottom, occludedLogical, occludedPhys, rejectMask, sawVideoSurface)) {
                    return false;
                }
            }
        }
    }

    const QRectF sceneRectF = item->mapToScene(QRectF(QPointF(0, 0), item->size()));
    const QRect sceneRect = sceneRectF.toAlignedRect();
    const QRect visibleSceneRect = sceneRect.intersected(output->geometry());
    if (!sceneRect.isEmpty() && (visibleSceneRect.isEmpty() || !regionActuallyContains(occludedLogical, visibleSceneRect))) {
        const bool surfHasBlockingEffects = item->hasEffects() && !allowStaticShellEffects;
        if (topToBottom.size() >= kMaxDirectPlanes || surfHasBlockingEffects) {
            if ((rejectMask & (1u << 10)) == 0) {
                rejectMask |= (1u << 10);
                qInfo("MojitoHwcEglLayer: multi-plane skip (planes=%zu/max=%u or surfHasEffects=%d win=%s)",
                      topToBottom.size(), kMaxDirectPlanes, item->hasEffects() ? 1 : 0,
                      qPrintable(window->resourceClass()));
            }
            return false;
        }
        auto *waylandSi = qobject_cast<KWin::SurfaceItemWayland *>(item);
        if (!waylandSi || !waylandSi->surface()) {
            if ((rejectMask & (1u << 11)) == 0) {
                rejectMask |= (1u << 11);
                qInfo("MojitoHwcEglLayer: multi-plane skip (non-wayland surface win=%s)", qPrintable(window->resourceClass()));
            }
            return false;
        }
        KWin::GraphicsBuffer *buf = waylandSi->surface()->buffer();
        if (!buf) {
            return false;
        }
        const KWin::DmaBufAttributes *attrs = buf->dmabufAttributes();
        if (attrs && isVideoDrmFormat(attrs->format)) {
            sawVideoSurface = true;
        }
        if (!attrs || attrs->planeCount != 1 || attrs->offset[0] != 0 || !attrs->fd[0].isValid()
            || attrs->width <= 0 || attrs->height <= 0) {
            if ((rejectMask & (1u << 12)) == 0) {
                rejectMask |= (1u << 12);
                qInfo("MojitoHwcEglLayer: multi-plane skip (non-dmabuf or invalid attrs=%p planes=%d win=%s size=%dx%d)",
                      static_cast<const void *>(attrs), attrs ? attrs->planeCount : -1,
                      qPrintable(window->resourceClass()),
                      attrs ? attrs->width : -1, attrs ? attrs->height : -1);
            }
            return false;
        }
        if (!isDirectScanoutFormatAllowed(attrs->format, attrs->modifier)) {
            if ((rejectMask & (1u << 13)) == 0) {
                rejectMask |= (1u << 13);
                qInfo("MojitoHwcEglLayer: multi-plane skip (fmt=0x%x mod=0x%llx %dx%d stride=%u win=%s)",
                      attrs->format, static_cast<unsigned long long>(attrs->modifier),
                      attrs->width, attrs->height, attrs->pitch[0], qPrintable(window->resourceClass()));
            }
            return false;
        }
        if (item->bufferTransform() != KWin::OutputTransform::Kind::Normal) {
            return false;
        }
        const KWin::ColorPipeline colorPipeline =
            KWin::ColorPipeline::create(item->colorDescription(), output->colorDescription(), item->renderingIntent());
        if (!colorPipeline.isIdentity()) {
            if ((rejectMask & (1u << 14)) == 0) {
                rejectMask |= (1u << 14);
                qInfo("MojitoHwcEglLayer: multi-plane skip (non-identity colorPipeline win=%s)",
                      qPrintable(window->resourceClass()));
            }
            return false;
        }

        const qreal scale = output->scale();
        const QRectF localRect = sceneRectF.translated(-output->geometryF().topLeft());
        const int dstL = static_cast<int>(std::lround(localRect.left() * scale));
        const int dstT = static_cast<int>(std::lround(localRect.top() * scale));
        const int dstR = static_cast<int>(std::lround(localRect.right() * scale));
        const int dstB = static_cast<int>(std::lround(localRect.bottom() * scale));
        const QRect dstRect(dstL, dstT, dstR - dstL, dstB - dstT);
        const QRect clippedDst = dstRect.intersected(fullPhysRect);
        if (dstRect.width() <= 0 || dstRect.height() <= 0 || clippedDst.isEmpty()) {
            if ((rejectMask & (1u << 15)) == 0) {
                rejectMask |= (1u << 15);
                qInfo("MojitoHwcEglLayer: multi-plane skip (dstRect=%d,%d %dx%d offscreen vs %dx%d win=%s)",
                      dstRect.x(), dstRect.y(), dstRect.width(), dstRect.height(),
                      fullPhysRect.width(), fullPhysRect.height(), qPrintable(window->resourceClass()));
            }
            return false;
        }

        const QRectF srcBox = item->bufferSourceBox();
        const QRect rawSrcRect(
            static_cast<int>(std::lround(srcBox.x())),
            static_cast<int>(std::lround(srcBox.y())),
            static_cast<int>(std::lround(srcBox.width())),
            static_cast<int>(std::lround(srcBox.height())));
        const QRect bufBounds(0, 0, attrs->width, attrs->height);
        if (srcBox.width() <= 0.0 || srcBox.height() <= 0.0
            || rawSrcRect.width() <= 0 || rawSrcRect.height() <= 0
            || !bufBounds.contains(rawSrcRect)) {
            if ((rejectMask & (1u << 16)) == 0) {
                rejectMask |= (1u << 16);
                qInfo("MojitoHwcEglLayer: multi-plane skip (srcRect=%d,%d %dx%d buf=%dx%d win=%s)",
                      rawSrcRect.x(), rawSrcRect.y(), rawSrcRect.width(), rawSrcRect.height(),
                      attrs->width, attrs->height, qPrintable(window->resourceClass()));
            }
            return false;
        }

        QRect srcRect = rawSrcRect;
        if (clippedDst != dstRect) {
            const double scaleX = srcBox.width() / static_cast<double>(dstRect.width());
            const double scaleY = srcBox.height() / static_cast<double>(dstRect.height());
            const double cl = srcBox.x() + static_cast<double>(clippedDst.x() - dstRect.x()) * scaleX;
            const double ct = srcBox.y() + static_cast<double>(clippedDst.y() - dstRect.y()) * scaleY;
            const double cr = srcBox.x() + static_cast<double>(clippedDst.x() + clippedDst.width() - dstRect.x()) * scaleX;
            const double cb = srcBox.y() + static_cast<double>(clippedDst.y() + clippedDst.height() - dstRect.y()) * scaleY;
            const int rx = std::clamp(static_cast<int>(std::lround(cl)), 0, attrs->width - 1);
            const int ry = std::clamp(static_cast<int>(std::lround(ct)), 0, attrs->height - 1);
            const int rr = std::clamp(static_cast<int>(std::lround(cr)), rx + 1, attrs->width);
            const int rb = std::clamp(static_cast<int>(std::lround(cb)), ry + 1, attrs->height);
            srcRect = QRect(rx, ry, rr - rx, rb - ry);
            if (srcRect.width() <= 0 || srcRect.height() <= 0 || !bufBounds.contains(srcRect)) {
                return false;
            }
        }

        const float alpha = static_cast<float>(std::clamp(window->opacity() * item->opacity(), 0.0, 1.0));
        if (alpha <= 0.001f) {
            // Effectively invisible surface.
        } else {
            const bool formatNoAlpha = (attrs->format == DRM_FORMAT_XBGR8888 || attrs->format == DRM_FORMAT_XRGB8888);
            const QRegion surfOpaque = item->opaque();
            const QRect surfLocalFloor(0, 0,
                                       std::max(1, static_cast<int>(std::floor(item->size().width()))),
                                       std::max(1, static_cast<int>(std::floor(item->size().height()))));
            const bool fullyOpaque = (alpha >= 0.999f)
                && (formatNoAlpha || regionActuallyContains(surfOpaque, surfLocalFloor));

            // Crop bottom planes tightly to their physically uncovered bounding rect (e.g. desktop
            // wallpaper behind maximized Chrome) so SDM MultiRect can pack vertically disjoint
            // planes onto the same SSPP hardware pipes and avoid scanning occluded pixels.
            QRect effSrcRect = srcRect;
            QRect effDstRect = clippedDst;
            if (!occludedPhys.isEmpty()) {
                const QRegion uncoveredPhys = QRegion(clippedDst) - occludedPhys;
                if (uncoveredPhys.isEmpty()) {
                    goto traverse_below_children;
                }
                const QRect cropDst = uncoveredPhys.boundingRect().intersected(clippedDst);
                if (!cropDst.isEmpty() && cropDst != clippedDst) {
                    const double scaleX = static_cast<double>(srcRect.width()) / static_cast<double>(clippedDst.width());
                    const double scaleY = static_cast<double>(srcRect.height()) / static_cast<double>(clippedDst.height());
                    const int cx = std::clamp(srcRect.x() + static_cast<int>(std::lround(static_cast<double>(cropDst.x() - clippedDst.x()) * scaleX)),
                                              srcRect.x(), srcRect.x() + srcRect.width() - 1);
                    const int cy = std::clamp(srcRect.y() + static_cast<int>(std::lround(static_cast<double>(cropDst.y() - clippedDst.y()) * scaleY)),
                                              srcRect.y(), srcRect.y() + srcRect.height() - 1);
                    const int cr = std::clamp(srcRect.x() + static_cast<int>(std::lround(static_cast<double>(cropDst.x() + cropDst.width() - clippedDst.x()) * scaleX)),
                                              cx + 1, srcRect.x() + srcRect.width());
                    const int cb = std::clamp(srcRect.y() + static_cast<int>(std::lround(static_cast<double>(cropDst.y() + cropDst.height() - clippedDst.y()) * scaleY)),
                                              cy + 1, srcRect.y() + srcRect.height());
                    if (cr > cx && cb > cy) {
                        effSrcRect = QRect(cx, cy, cr - cx, cb - cy);
                        effDstRect = cropDst;
                    }
                }
            }

            if (fullyOpaque) {
                occludedLogical += visibleSceneRect;
                occludedPhys += clippedDst;
            } else if (alpha >= 0.999f && !surfOpaque.isEmpty()) {
                occludedLogical += (item->mapToScene(surfOpaque) & output->geometry());
            }

            MultiPlaneCandidate cand{};
            cand.surfaceItem = item;
            cand.buffer = buf;
            cand.width = static_cast<uint32_t>(attrs->width);
            cand.height = static_cast<uint32_t>(attrs->height);
            cand.format = attrs->format;
            cand.pitch = attrs->pitch[0];
            cand.offset = attrs->offset[0];
            cand.modifier = attrs->modifier;
            cand.dmabufFd = attrs->fd[0].get();
            cand.srcBox = srcBox;
            cand.srcRect = effSrcRect;
            cand.dstRect = effDstRect;
            cand.opaque = fullyOpaque;
            cand.alpha = alpha;
            topToBottom.push_back(cand);
        }
    }

traverse_below_children:
    for (; it != children.rend(); ++it) {
        KWin::Item *child = *it;
        if (child->isVisible()) {
            const QRect childRect = child->mapToScene(child->boundingRect()).toAlignedRect();
            if (!regionActuallyContains(occludedLogical, childRect)) {
                auto *childSurf = qobject_cast<KWin::SurfaceItem *>(child);
                if (!childSurf || !collectSubtreeCandidates(childSurf, window, output, fullPhysRect, allowStaticShellEffects, topToBottom, occludedLogical, occludedPhys, rejectMask, sawVideoSurface)) {
                    return false;
                }
            }
        }
    }
    return true;
}

} // namespace

MojitoHwcEglLayer::MojitoHwcEglLayer(KWin::Output *output, MojitoHwcEglBackend *backend)
    : KWin::OutputLayer(output)
    , m_backend(backend)
{
    const bool hasAndroidDrm = (m_backend && m_backend->drmDevice() != nullptr
        && m_backend->backend() && !m_backend->backend()->isVirtualDrmDevice());

    bool valid = false;
    const int envVal = qEnvironmentVariableIntValue("MOJITO_HWC_DIRECT_SCANOUT", &valid);
    m_directScanoutEnabled = hasAndroidDrm && !(valid && envVal == 0);

    bool mpValid = false;
    const int mpEnv = qEnvironmentVariableIntValue("MOJITO_HWC_MULTI_PLANE", &mpValid);
    m_multiPlaneEnabled = hasAndroidDrm && !(mpValid && mpEnv == 0);

    m_directHoldFallbackTimer.setSingleShot(true);
    m_directHoldFallbackTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_directHoldFallbackTimer, &QTimer::timeout, this, &MojitoHwcEglLayer::onDirectHoldFallbackTimeout);
}

MojitoHwcEglLayer::~MojitoHwcEglLayer()
{
    if (m_backend && m_backend->openglContext()) {
        m_backend->makeCurrent();
    }
    resetSwapchain();
    releaseDummyTarget();
}

std::shared_ptr<KWin::GLTexture> MojitoHwcEglLayer::texture() const
{
    return m_currentTexture ? m_currentTexture : m_dummyTexture;
}

KWin::DrmDevice *MojitoHwcEglLayer::scanoutDevice() const
{
    if (!m_backend || !m_backend->backend() || m_backend->backend()->isVirtualDrmDevice()) {
        return nullptr;
    }
    return m_backend->drmDevice();
}

QHash<uint32_t, QList<uint64_t>> MojitoHwcEglLayer::supportedDrmFormats() const
{
    if (!scanoutDevice()) {
        return {};
    }
    // Advertise the exact QTI SDM HWC3 direct-scanout compatible formats directly (do not
    // filter by Mesa Zink's EGL sampling modifiers since direct scanout bypasses KWin GL
    // completely and goes straight to QTI Gralloc4 -> SurfaceFlinger -> SDM).
    return {
        // Adreno 830 Gen8 UBWC bring-up toggle: set MOJITO_WSI_FORCE_LINEAR=1 to force linear scanout
        {DRM_FORMAT_XBGR8888, qEnvironmentVariableIntValue("MOJITO_WSI_FORCE_LINEAR") == 1
            ? QList<uint64_t>{DRM_FORMAT_MOD_LINEAR}
            : QList<uint64_t>{DRM_FORMAT_MOD_QCOM_COMPRESSED, DRM_FORMAT_MOD_LINEAR}},
        {DRM_FORMAT_ABGR8888, qEnvironmentVariableIntValue("MOJITO_WSI_FORCE_LINEAR") == 1
            ? QList<uint64_t>{DRM_FORMAT_MOD_LINEAR}
            : QList<uint64_t>{DRM_FORMAT_MOD_QCOM_COMPRESSED, DRM_FORMAT_MOD_LINEAR}},
        {DRM_FORMAT_XRGB8888, {DRM_FORMAT_MOD_LINEAR}},
        {DRM_FORMAT_ARGB8888, {DRM_FORMAT_MOD_LINEAR}},
    };
}

bool MojitoHwcEglLayer::ensureDummyTarget(const QSize &nativeSize)
{
    if (m_dummyFramebuffer && m_dummyTexture && m_dummyTexture->size() == nativeSize && m_dummyFramebuffer->valid()) {
        return true;
    }

    releaseDummyTarget();

    std::shared_ptr<KWin::GLTexture> tex = KWin::GLTexture::allocate(GL_RGBA8, nativeSize);
    if (!tex) {
        qWarning("MojitoHwcEglLayer: failed to allocate dummy texture %dx%d", nativeSize.width(), nativeSize.height());
        return false;
    }

    auto fbo = std::make_unique<KWin::GLFramebuffer>(tex.get());
    if (!fbo->valid()) {
        qWarning("MojitoHwcEglLayer: failed to create dummy GLFramebuffer %dx%d", nativeSize.width(), nativeSize.height());
        return false;
    }

    m_dummyTexture = std::move(tex);
    m_dummyFramebuffer = std::move(fbo);
    m_dummyNeedsFullRepaint = true;
    return true;
}

void MojitoHwcEglLayer::releaseDummyTarget()
{
    m_dummyFramebuffer.reset();
    m_dummyTexture.reset();
    m_dummyNeedsFullRepaint = true;
}

void MojitoHwcEglLayer::clearDirectCache(bool notifyAndroid)
{
    m_directHoldFallbackTimer.stop();
    m_directBufHoldStartNs = std::chrono::nanoseconds::zero();
    m_directBufHoldTimedOut = false;
    m_pendingDirectBufId = 0;
    m_hasPendingMultiPlane = false;
    m_latchedPlaneCount = 0;
    m_latchedPlaneBufIds.fill(0);
    std::vector<std::pair<KWin::GraphicsBuffer *, uint32_t>> refsToRelease;
    refsToRelease.reserve(m_directById.size());
    std::vector<uint32_t> idsToUnregister;
    if (notifyAndroid) {
        idsToUnregister.reserve(m_directById.size());
    }

    for (auto &[id, entry] : m_directById) {
        if (!entry) {
            continue;
        }
        QObject::disconnect(entry->destroyedConn);
        if (entry->releaseFenceNotifier) {
            entry->releaseFenceNotifier->setEnabled(false);
            entry->releaseFenceNotifier.reset();
        }
        if (entry->releaseFenceFd >= 0) {
            ::close(entry->releaseFenceFd);
            entry->releaseFenceFd = -1;
        }
        entry->inFlightReleasePoint.reset();
        const uint32_t count = std::exchange(entry->inFlightCount, 0u);
        KWin::GraphicsBuffer *ref = std::exchange(entry->inFlightRef, nullptr);
        if (ref && count > 0) {
            refsToRelease.emplace_back(ref, count);
        }
        if (notifyAndroid) {
            idsToUnregister.push_back(id);
        }
    }
    m_directById.clear();
    m_directIdByBuffer.clear();
    m_latchedPlaneCount = 0;
    m_latchedPlaneBufIds.fill(0);
    m_hasPendingMultiPlane = false;
    m_waitingForDirectBufRelease = false;
    m_loggedDirectScanoutActive = false;
    m_loggedMultiPlaneCount = 0;
    m_loggedDirectRejectMask = 0;
    m_loggedMultiPlaneRejectMask = 0;

    if (notifyAndroid && m_backend && m_backend->backend()) {
        for (uint32_t id : idsToUnregister) {
            m_backend->backend()->sendUnregisterDirectBuf(id);
        }
    }
    for (const auto &[buf, count] : refsToRelease) {
        for (uint32_t i = 0; i < count; ++i) {
            buf->unref();
        }
    }
}

bool MojitoHwcEglLayer::isLatchedOnAnyPlane(uint32_t bufId) const
{
    if (bufId == 0) {
        return false;
    }
    const uint32_t count = std::min(m_latchedPlaneCount, kMaxDirectPlanes);
    for (uint32_t p = 0; p < count; ++p) {
        if (m_latchedPlaneBufIds[p] == bufId) {
            return true;
        }
    }
    return false;
}

bool MojitoHwcEglLayer::evictOneDirectBuf(const uint32_t *protectedIds, size_t protectedCount)
{
    uint32_t victimId = 0;
    uint64_t oldestSeq = UINT64_MAX;
    for (const auto &[id, entry] : m_directById) {
        if (!entry || entry->inFlightCount > 0 || entry->inFlightRef || entry->releaseFenceNotifier) {
            continue;
        }
        bool isProtected = false;
        for (size_t i = 0; i < protectedCount; ++i) {
            if (protectedIds[i] == id) {
                isProtected = true;
                break;
            }
        }
        if (isProtected) {
            continue;
        }
        if (entry->lastUsedSeq < oldestSeq) {
            oldestSeq = entry->lastUsedSeq;
            victimId = id;
        }
    }
    if (victimId == 0) {
        return false;
    }
    auto it = m_directById.find(victimId);
    if (it == m_directById.end()) {
        return false;
    }
    auto entry = std::move(it->second);
    m_directById.erase(it);
    if (entry) {
        QObject::disconnect(entry->destroyedConn);
        if (entry->buffer) {
            m_directIdByBuffer.erase(entry->buffer);
        }
        if (m_backend && m_backend->backend()) {
            m_backend->backend()->sendUnregisterDirectBuf(victimId);
        }
    }
    return true;
}

bool MojitoHwcEglLayer::registerDirectBuf(KWin::GraphicsBuffer *buffer, uint32_t width, uint32_t height,
                                         uint32_t format, uint32_t strideBytes, uint32_t offsetBytes,
                                         uint64_t modifier, int dmabufFd,
                                         const uint32_t *protectedIds, size_t protectedCount)
{
    if (m_directById.size() >= kMaxDirectScanoutCache && !evictOneDirectBuf(protectedIds, protectedCount)) {
        return false;
    }
    const uint32_t bufId = ++m_nextDirectBufId;
    if (bufId == 0) {
        return false;
    }
    if (!m_backend->backend()->sendRegisterDirectBuf(bufId, width, height, format,
                                                     strideBytes, offsetBytes, modifier, dmabufFd)) {
        return false;
    }
    auto entry = std::make_unique<DirectBufEntry>();
    entry->bufId = bufId;
    entry->buffer = buffer;
    entry->state = DirectBufEntry::State::Registering;
    entry->lastUsedSeq = ++m_directUseSeq;
    entry->destroyedConn = connect(buffer, &QObject::destroyed, this, [this, bufId]() {
        onDirectBufDestroyed(bufId);
    });
    m_directById.emplace(bufId, std::move(entry));
    m_directIdByBuffer.emplace(buffer, bufId);
    return true;
}

void MojitoHwcEglLayer::finishDirectBufRelease(uint32_t bufId)
{
    auto it = m_directById.find(bufId);
    if (it == m_directById.end() || !it->second) {
        return;
    }
    DirectBufEntry &entry = *it->second;
    if (entry.releaseFenceNotifier) {
        entry.releaseFenceNotifier->setEnabled(false);
        entry.releaseFenceNotifier.reset();
    }
    if (entry.releaseFenceFd >= 0) {
        ::close(entry.releaseFenceFd);
        entry.releaseFenceFd = -1;
    }
    const uint32_t remaining = std::exchange(entry.inFlightCount, 0u);
    for (uint32_t p = 0; p < kMaxDirectPlanes; ++p) {
        if (m_latchedPlaneBufIds[p] == bufId) {
            m_latchedPlaneBufIds[p] = 0;
        }
    }
    entry.inFlightReleasePoint.reset();
    KWin::GraphicsBuffer *ref = std::exchange(entry.inFlightRef, nullptr);
    if (ref) {
        const uint32_t unrefs = remaining > 0 ? remaining : 1u;
        for (uint32_t i = 0; i < unrefs; ++i) {
            ref->unref();
        }
    }
    if (m_waitingForDirectBufRelease) {
        m_waitingForDirectBufRelease = false;
        m_directHoldFallbackTimer.stop();
        addRepaint(QRect(0, 0, 1, 1));
        if (m_output && m_output->renderLoop()) {
            m_output->renderLoop()->scheduleRepaint();
        }
    }
}

void MojitoHwcEglLayer::onDirectHoldFallbackTimeout()
{
    if (!m_waitingForDirectBufRelease) {
        return;
    }
    m_waitingForDirectBufRelease = false;
    m_directBufHoldTimedOut = true;
    addRepaint(QRect(0, 0, 1, 1));
    if (m_output && m_output->renderLoop()) {
        m_output->renderLoop()->scheduleRepaint();
    }
}

void MojitoHwcEglLayer::onDirectBufDestroyed(uint32_t bufId)
{
    auto it = m_directById.find(bufId);
    if (it == m_directById.end()) {
        return;
    }
    auto entry = std::move(it->second);
    m_directById.erase(it);
    for (uint32_t p = 0; p < kMaxDirectPlanes; ++p) {
        if (m_latchedPlaneBufIds[p] == bufId) {
            m_latchedPlaneBufIds[p] = 0;
        }
    }
    if (entry) {
        QObject::disconnect(entry->destroyedConn);
        if (entry->buffer) {
            m_directIdByBuffer.erase(entry->buffer);
        }
        if (entry->releaseFenceNotifier) {
            entry->releaseFenceNotifier->setEnabled(false);
            entry->releaseFenceNotifier.reset();
        }
        if (entry->releaseFenceFd >= 0) {
            ::close(entry->releaseFenceFd);
            entry->releaseFenceFd = -1;
        }
        entry->inFlightReleasePoint.reset();
        if (m_backend && m_backend->backend()) {
            m_backend->backend()->sendUnregisterDirectBuf(bufId);
        }
    }
}

void MojitoHwcEglLayer::markSwapchainSlotsFullDirty()
{
    for (uint32_t i = 0; i < m_slotCount; ++i) {
        if (m_slots[i].valid) {
            m_slots[i].pendingDamage = KWin::infiniteRegion();
        }
    }
}

void MojitoHwcEglLayer::onDirectBufAck(uint32_t bufId, bool accepted)
{
    auto it = m_directById.find(bufId);
    if (it == m_directById.end() || !it->second) {
        return;
    }
    it->second->state = accepted ? DirectBufEntry::State::Ready : DirectBufEntry::State::Rejected;
    if (m_waitingForDirectBufRelease) {
        m_waitingForDirectBufRelease = false;
        m_directHoldFallbackTimer.stop();
        addRepaint(QRect(0, 0, 1, 1));
        if (m_output && m_output->renderLoop()) {
            m_output->renderLoop()->scheduleRepaint();
        }
    }
}

void MojitoHwcEglLayer::releaseDirectBuf(uint32_t bufId, KWin::FileDescriptor &&releaseFenceFd)
{
    auto it = m_directById.find(bufId);
    if (it == m_directById.end() || !it->second) {
        return;
    }
    DirectBufEntry &entry = *it->second;
    if (entry.inFlightCount > 1) {
        // Released from an older plane index after an atomic plane-index shift; the newer plane
        // still owns and scans out the exact same read-only buffer, so keep it latched and only
        // drop the extra reference count.
        entry.inFlightCount--;
        if (entry.inFlightRef) {
            entry.inFlightRef->unref();
        }
        if (m_waitingForDirectBufRelease) {
            m_waitingForDirectBufRelease = false;
            m_directHoldFallbackTimer.stop();
            addRepaint(QRect(0, 0, 1, 1));
            if (m_output && m_output->renderLoop()) {
                m_output->renderLoop()->scheduleRepaint();
            }
        }
        return;
    }
    if (entry.inFlightReleasePoint && releaseFenceFd.isValid()) {
        entry.inFlightReleasePoint->addReleaseFence(releaseFenceFd);
    }
    if (releaseFenceFd.isValid()) {
        struct pollfd pfd{};
        pfd.fd = releaseFenceFd.get();
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, 0) == 1 && (pfd.revents & (POLLIN | POLLERR | POLLHUP))) {
            releaseFenceFd.reset();
        }
    }
    if (!releaseFenceFd.isValid()) {
        finishDirectBufRelease(bufId);
        return;
    }
    // Wait asynchronously on SF's release sync_file before releasing wl_buffer back to the client
    // so the client never overwrites a dmabuf still being scanned out by SDM.
    if (entry.releaseFenceNotifier) {
        entry.releaseFenceNotifier->setEnabled(false);
        entry.releaseFenceNotifier.reset();
    }
    if (entry.releaseFenceFd >= 0) {
        ::close(entry.releaseFenceFd);
    }
    entry.releaseFenceFd = releaseFenceFd.take();
    entry.releaseFenceNotifier = std::make_unique<QSocketNotifier>(entry.releaseFenceFd, QSocketNotifier::Read, this);
    connect(entry.releaseFenceNotifier.get(), &QSocketNotifier::activated, this, [this, bufId]() {
        finishDirectBufRelease(bufId);
    });
}

bool MojitoHwcEglLayer::doImportScanoutBuffer(KWin::GraphicsBuffer *buffer, const KWin::ColorDescription &color,
                                             KWin::RenderingIntent intent, const std::shared_ptr<KWin::OutputFrame> &frame)
{
    (void)frame;

    // When multi-plane direct scanout is enabled, handle 1-plane fullscreen and 2..4-plane
    // desktop uniformly via tryPrepareMultiPlaneScanout() (SHWC_TYPE_PRESENT_LAYERS) so
    // transitions between 1 and N planes never bounce between ShengLinuxMain and MojitoLinuxPlane*
    // and always preserve explicit sync (bufferReleasePoint) and kPlaneFlagReuseBuf.
    if (m_multiPlaneEnabled) {
        return false;
    }

    if (!m_directScanoutEnabled || !m_swapchainActive || !buffer || !m_output || !m_backend || !m_backend->backend()) {
        return false;
    }
    auto *mojitoOutput = static_cast<MojitoHwcOutput *>(m_output);
    const bool visible = !mojitoOutput->isInhibitedByVisibility() && mojitoOutput->queryDisplayVisible();
    if (!visible || m_swapchainSize != m_output->modeSize()) {
        return false;
    }
    if (offloadTransform() != KWin::OutputTransform::Kind::Normal) {
        if ((m_loggedDirectRejectMask & 1u) == 0) {
            m_loggedDirectRejectMask |= 1u;
            qInfo("MojitoHwcEglLayer: direct scanout skip (transform)");
        }
        return false;
    }
    const KWin::ColorPipeline colorPipeline =
        KWin::ColorPipeline::create(color, m_output->colorDescription(), intent);
    if (!colorPipeline.isIdentity()) {
        if ((m_loggedDirectRejectMask & 2u) == 0) {
            m_loggedDirectRejectMask |= 2u;
            qInfo("MojitoHwcEglLayer: direct scanout skip (non-identity color pipeline tf=%d)",
                  static_cast<int>(color.transferFunction().type));
        }
        return false;
    }
    const QRect fullRect(QPoint(0, 0), m_swapchainSize);
    if (targetRect() != fullRect || sourceRect() != QRectF(fullRect)) {
        if ((m_loggedDirectRejectMask & 4u) == 0) {
            m_loggedDirectRejectMask |= 4u;
            qInfo("MojitoHwcEglLayer: direct scanout skip (rect target=%d,%d %dx%d src=%.1f,%.1f %.1fx%.1f swap=%dx%d)",
                  targetRect().x(), targetRect().y(), targetRect().width(), targetRect().height(),
                  sourceRect().x(), sourceRect().y(), sourceRect().width(), sourceRect().height(),
                  fullRect.width(), fullRect.height());
        }
        return false;
    }
    const KWin::DmaBufAttributes *attrs = buffer->dmabufAttributes();
    if (!attrs || attrs->planeCount != 1 || attrs->offset[0] != 0 || !attrs->fd[0].isValid()
        || attrs->width != m_swapchainSize.width() || attrs->height != m_swapchainSize.height()) {
        if ((m_loggedDirectRejectMask & 8u) == 0) {
            m_loggedDirectRejectMask |= 8u;
            qInfo("MojitoHwcEglLayer: direct scanout skip (dmabuf attrs planes=%d size=%dx%d off=%u)",
                  attrs ? attrs->planeCount : -1,
                  attrs ? attrs->width : -1,
                  attrs ? attrs->height : -1,
                  attrs ? attrs->offset[0] : 0u);
        }
        return false;
    }
    if (!isDirectScanoutFormatAllowed(attrs->format, attrs->modifier)) {
        if ((m_loggedDirectRejectMask & 16u) == 0) {
            m_loggedDirectRejectMask |= 16u;
            qInfo("MojitoHwcEglLayer: direct scanout skip (fmt=0x%x mod=0x%llx)",
                  attrs->format, static_cast<unsigned long long>(attrs->modifier));
        }
        return false;
    }

    auto idIt = m_directIdByBuffer.find(buffer);
    if (idIt == m_directIdByBuffer.end()) {
        registerDirectBuf(buffer,
                          static_cast<uint32_t>(attrs->width),
                          static_cast<uint32_t>(attrs->height),
                          attrs->format,
                          attrs->pitch[0],
                          attrs->offset[0],
                          attrs->modifier,
                          attrs->fd[0].get());
        // Composite this initial registration frame via normal GL; subsequent frames scan out directly
        // as soon as Android ACKs the imported QTI AHardwareBuffer.
        return false;
    }

    auto entryIt = m_directById.find(idIt->second);
    if (entryIt == m_directById.end() || !entryIt->second) {
        m_directIdByBuffer.erase(idIt);
        return false;
    }
    DirectBufEntry &entry = *entryIt->second;
    entry.lastUsedSeq = ++m_directUseSeq;
    if (entry.state != DirectBufEntry::State::Ready || entry.inFlightCount > 0 || entry.inFlightRef || entry.releaseFenceNotifier) {
        return false;
    }

    buffer->ref();
    entry.inFlightRef = buffer;
    entry.inFlightCount = 1;
    markSwapchainSlotsFullDirty();

    m_latchedPlaneCount = 0;
    m_latchedPlaneBufIds.fill(0);
    m_hasPendingMultiPlane = false;
    m_pendingPresentSlot = -1;
    m_pendingRenderFence.reset();
    m_pendingDirectBufId = entry.bufId;
    m_pendingDamageRect = fullRect;

    if (!m_loggedDirectScanoutActive) {
        m_loggedDirectScanoutActive = true;
        qInfo("MojitoHwcEglLayer: direct scanout active (buf_id=%u %dx%d fmt=0x%x mod=0x%llx)",
              entry.bufId, attrs->width, attrs->height, attrs->format,
              static_cast<unsigned long long>(attrs->modifier));
    }
    return true;
}

void MojitoHwcEglLayer::probeVisibleVideoSurfaces() const
{
    if (!m_output) {
        return;
    }
    KWin::Workspace *ws = KWin::workspace();
    if (!ws) {
        return;
    }
    const QList<KWin::Window *> &stack = ws->stackingOrder();
    for (int i = stack.count() - 1; i >= 0; --i) {
        KWin::Window *window = stack[i];
        if (!window || window->isDeleted() || !window->isOnOutput(m_output)) {
            continue;
        }
        KWin::WindowItem *wi = window->windowItem();
        if (!wi || !wi->isVisible() || window->opacity() <= 0.0) {
            continue;
        }
        if (surfaceSubtreeHasVideoSignal(wi->surfaceItem())) {
            static_cast<MojitoHwcOutput *>(m_output)->notifyMediaActivity();
            return;
        }
    }
}

MojitoHwcEglLayer::MultiPlaneResult MojitoHwcEglLayer::tryPrepareMultiPlaneScanout()
{
    auto fallbackGl = [this](const char *reason) -> MultiPlaneResult {
        m_directBufHoldStartNs = std::chrono::nanoseconds::zero();
        m_directBufHoldTimedOut = false;
        m_directHoldFallbackTimer.stop();
        m_lastMultiPlaneFallbackReason = reason;
        return MultiPlaneResult::FallbackToGL;
    };

    if (!m_directScanoutEnabled || !m_multiPlaneEnabled || !m_swapchainActive
        || !m_output || !m_backend || !m_backend->backend()) {
        return fallbackGl("disabled-or-no-swapchain");
    }
    auto *mojitoOutput = static_cast<MojitoHwcOutput *>(m_output);
    const bool visible = !mojitoOutput->isInhibitedByVisibility() && mojitoOutput->queryDisplayVisible();
    if (!visible || m_swapchainSize != m_output->modeSize()) {
        return fallbackGl("invisible-or-size-mismatch");
    }
    if (m_output->transform() != KWin::OutputTransform::Kind::Normal) {
        return fallbackGl("transform");
    }
    if (KWin::effects && (KWin::effects->blocksDirectScanout() || KWin::effects->hasActiveFullScreenEffect())) {
        if ((m_loggedMultiPlaneRejectMask & 1u) == 0) {
            m_loggedMultiPlaneRejectMask |= 1u;
            qInfo("MojitoHwcEglLayer: multi-plane skip (effect blocks direct scanout)");
        }
        return fallbackGl("effect-blocks");
    }

    // Require hardware cursor whenever a pointer cursor is visible on this output so the
    // software cursor sublayer is never hidden behind multi-plane direct scanout.
    if (auto *cursors = KWin::Cursors::self(); cursors && !cursors->isCursorHidden()) {
        if (const KWin::Cursor *cursor = cursors->currentCursor(); cursor && cursor->isOnOutput(m_output)) {
            KWin::OutputLayer *cursorLyr = m_backend->cursorLayer(m_output);
            if (!cursorLyr || !cursorLyr->isEnabled()) {
                if ((m_loggedMultiPlaneRejectMask & (1u << 6)) == 0) {
                    m_loggedMultiPlaneRejectMask |= (1u << 6);
                    qInfo("MojitoHwcEglLayer: multi-plane skip (hw cursor layer not enabled)");
                }
                return fallbackGl("hw-cursor-disabled");
            }
        }
    }

    KWin::Workspace *ws = KWin::workspace();
    KWin::WorkspaceScene *scene = KWin::Compositor::self() ? KWin::Compositor::self()->scene() : nullptr;
    if (!ws || !scene) {
        return fallbackGl("no-scene");
    }

    if (KWin::Item *overlay = scene->overlayItem()) {
        const auto overlayChildren = overlay->childItems();
        for (KWin::Item *c : overlayChildren) {
            if (c && c->isVisible()) {
                if ((m_loggedMultiPlaneRejectMask & (1u << 7)) == 0) {
                    m_loggedMultiPlaneRejectMask |= (1u << 7);
                    qInfo("MojitoHwcEglLayer: multi-plane skip (scene overlayItem visible)");
                }
                return fallbackGl("overlay-visible");
            }
        }
    }

    const QRect outputLogicalRect = m_output->geometry();
    const QRect fullPhysRect(QPoint(0, 0), m_swapchainSize);
    QRegion occludedLogical;
    QRegion occludedPhys;
    std::vector<MultiPlaneCandidate> topToBottom;
    topToBottom.reserve(kMaxDirectPlanes);
    bool sawVideoSurface = false;

    const QList<KWin::Window *> &stack = ws->stackingOrder();
    for (int i = stack.count() - 1; i >= 0; --i) {
        KWin::Window *window = stack[i];
        if (!window || window->isDeleted() || !window->isOnOutput(m_output)) {
            continue;
        }
        KWin::WindowItem *wi = window->windowItem();
        if (!wi || !wi->isVisible() || window->opacity() <= 0.0) {
            continue;
        }
        const QRect winSceneRect = wi->mapToScene(wi->boundingRect()).toAlignedRect().intersected(outputLogicalRect);
        if (winSceneRect.isEmpty() || regionActuallyContains(occludedLogical, winSceneRect)) {
            continue;
        }

        const bool isStaticShell = isStaticShellWindow(window);
        // Static Plasma shell docks/desktops can retain non-blocking ItemEffects (e.g. background
        // contrast/blur hints) even when completely idle while blocksDirectScanout() and
        // hasActiveFullScreenEffect() are false; allow them to participate as direct planes.
        const bool allowStaticShellEffects = isStaticShell && window->opacity() >= 0.999
            && !window->isInteractiveMove() && !window->isInteractiveResize();
        const bool hasBlockingWindowEffect = wi->hasEffects() && !allowStaticShellEffects;

        if (!window->isClient() || hasBlockingWindowEffect || window->isInteractiveMove() || window->isInteractiveResize()) {
            if ((m_loggedMultiPlaneRejectMask & (1u << 2)) == 0) {
                m_loggedMultiPlaneRejectMask |= (1u << 2);
                qInfo("MojitoHwcEglLayer: multi-plane skip (win=%s type=%d isClient=%d hasEffects=%d move=%d resize=%d)",
                      qPrintable(window->resourceClass()), static_cast<int>(window->windowType()),
                      window->isClient() ? 1 : 0, wi->hasEffects() ? 1 : 0,
                      window->isInteractiveMove() ? 1 : 0, window->isInteractiveResize() ? 1 : 0);
            }
            return fallbackGl("window-effect-or-move-resize");
        }

        KWin::SurfaceItem *rootSurface = wi->surfaceItem();
        const QRect rootSurfSceneRect = rootSurface
            ? rootSurface->mapToScene(QRectF(QPointF(0, 0), rootSurface->size())).toAlignedRect().intersected(outputLogicalRect)
            : QRect();

        if (KWin::DecorationItem *deco = wi->decorationItem(); deco && deco->isVisible()) {
            const QRect decoRect = deco->mapToScene(deco->boundingRect()).toAlignedRect().intersected(outputLogicalRect);
            const QRegion decoExposed = QRegion(decoRect) - occludedLogical - QRegion(rootSurfSceneRect);
            if (!decoExposed.isEmpty()) {
                if ((m_loggedMultiPlaneRejectMask & (1u << 3)) == 0) {
                    m_loggedMultiPlaneRejectMask |= (1u << 3);
                    qInfo("MojitoHwcEglLayer: multi-plane skip (decorationItem visible win=%s type=%d)",
                          qPrintable(window->resourceClass()), static_cast<int>(window->windowType()));
                }
                return fallbackGl("decoration-visible");
            }
        }
        // Floating windows with exposed drop shadows fall back to GL so shadows stay intact;
        // allow static Plasma dock/desktop surfaces and windows whose shadow margins are completely
        // off-screen or occluded to stay on direct HWC planes.
        if (!isStaticShell) {
            if (KWin::ShadowItem *shadow = wi->shadowItem(); shadow && shadow->isVisible()) {
                const QRect shadowRect = shadow->mapToScene(shadow->boundingRect()).toAlignedRect().intersected(outputLogicalRect);
                const QRegion shadowExposed = QRegion(shadowRect) - occludedLogical - QRegion(rootSurfSceneRect);
                if (!shadowExposed.isEmpty()) {
                    if ((m_loggedMultiPlaneRejectMask & (1u << 4)) == 0) {
                        m_loggedMultiPlaneRejectMask |= (1u << 4);
                        qInfo("MojitoHwcEglLayer: multi-plane skip (shadowItem visible win=%s type=%d)",
                              qPrintable(window->resourceClass()), static_cast<int>(window->windowType()));
                    }
                    return fallbackGl("shadow-visible");
                }
            }
        }

        if (!rootSurface || !rootSurface->isVisible()) {
            return fallbackGl("no-root-surface");
        }
        if (!collectSubtreeCandidates(rootSurface, window, m_output, fullPhysRect, allowStaticShellEffects, topToBottom, occludedLogical, occludedPhys, m_loggedMultiPlaneRejectMask, sawVideoSurface)) {
            if (sawVideoSurface) {
                mojitoOutput->notifyMediaActivity();
            }
            return fallbackGl("subtree-rejected");
        }
        if (regionActuallyContains(occludedLogical, outputLogicalRect)) {
            break;
        }
    }

    if (sawVideoSurface) {
        mojitoOutput->notifyMediaActivity();
    }

    if (topToBottom.empty() || !regionActuallyContains(occludedLogical, outputLogicalRect)) {
        if ((m_loggedMultiPlaneRejectMask & (1u << 5)) == 0 && !topToBottom.empty()) {
            m_loggedMultiPlaneRejectMask |= (1u << 5);
            const QRect occB = occludedLogical.boundingRect();
            qInfo("MojitoHwcEglLayer: multi-plane skip (uncovered: planes=%zu occ=%d,%d %dx%d out=%dx%d)",
                  topToBottom.size(), occB.x(), occB.y(), occB.width(), occB.height(),
                  outputLogicalRect.width(), outputLogicalRect.height());
        }
        return fallbackGl("uncovered");
    }

    std::reverse(topToBottom.begin(), topToBottom.end());
    const uint32_t planeCount = static_cast<uint32_t>(topToBottom.size());

    // Reject duplicate GraphicsBuffer* across two distinct planes in the same frame.
    for (uint32_t i = 0; i < planeCount; ++i) {
        for (uint32_t j = i + 1; j < planeCount; ++j) {
            if (topToBottom[i].buffer == topToBottom[j].buffer) {
                if ((m_loggedMultiPlaneRejectMask & (1u << 8)) == 0) {
                    m_loggedMultiPlaneRejectMask |= (1u << 8);
                    qInfo("MojitoHwcEglLayer: multi-plane skip (duplicate buffer across planes %u and %u)", i, j);
                }
                return fallbackGl("duplicate-buffer");
            }
        }
    }

    // Collect already-known IDs in this frame so LRU eviction never evicts a sibling plane.
    uint32_t protectedIds[kMaxDirectPlanes] = {};
    size_t protectedCount = 0;
    for (uint32_t p = 0; p < planeCount; ++p) {
        auto idIt = m_directIdByBuffer.find(topToBottom[p].buffer);
        if (idIt != m_directIdByBuffer.end()) {
            protectedIds[protectedCount++] = idIt->second;
        }
    }

    bool allReady = true;
    const char *notReadyReason = "direct-buf-not-ready";
    std::array<DirectBufEntry *, kMaxDirectPlanes> entries{};
    std::array<bool, kMaxDirectPlanes> reuseBuf{};

    for (uint32_t p = 0; p < planeCount; ++p) {
        const MultiPlaneCandidate &cand = topToBottom[p];
        auto idIt = m_directIdByBuffer.find(cand.buffer);
        if (idIt == m_directIdByBuffer.end()) {
            registerDirectBuf(cand.buffer, cand.width, cand.height, cand.format,
                              cand.pitch, cand.offset, cand.modifier, cand.dmabufFd,
                              protectedIds, protectedCount);
            if (auto newIt = m_directIdByBuffer.find(cand.buffer); newIt != m_directIdByBuffer.end()
                && protectedCount < kMaxDirectPlanes) {
                protectedIds[protectedCount++] = newIt->second;
            }
            allReady = false;
            notReadyReason = "direct-buf-registering";
            continue;
        }
        auto entryIt = m_directById.find(idIt->second);
        if (entryIt == m_directById.end() || !entryIt->second) {
            m_directIdByBuffer.erase(idIt);
            allReady = false;
            notReadyReason = "direct-buf-missing";
            continue;
        }
        DirectBufEntry &entry = *entryIt->second;
        entry.lastUsedSeq = ++m_directUseSeq;
        if (entry.state == DirectBufEntry::State::Rejected) {
            return fallbackGl("direct-buf-rejected");
        }
        if (entry.state != DirectBufEntry::State::Ready) {
            allReady = false;
            notReadyReason = "direct-buf-registering";
            continue;
        }
        const bool samePlaneReuse = (p < m_latchedPlaneCount && m_latchedPlaneBufIds[p] == entry.bufId
                                     && entry.inFlightCount > 0 && !entry.releaseFenceNotifier);
        const bool planeIndexShift = !samePlaneReuse && entry.inFlightCount > 0
            && entry.inFlightCount < kMaxDirectBufInFlightPerEntry
            && isLatchedOnAnyPlane(entry.bufId) && !entry.releaseFenceNotifier;
        const bool freshFree = (entry.inFlightCount == 0 && !entry.inFlightRef && !entry.releaseFenceNotifier);
        if (!samePlaneReuse && !planeIndexShift && !freshFree) {
            allReady = false;
            notReadyReason = entry.releaseFenceNotifier ? "direct-buf-release-fence" : "direct-buf-in-flight";
            continue;
        }
        entries[p] = &entry;
        reuseBuf[p] = samePlaneReuse;
    }

    if (!allReady) {
        // Trigger a follow-up composite once the pending direct-buf ACK or release arrives.
        // If other planes are already latched, allow brief mode transitions
        // without tearing down MojitoLinuxPlane* for a single GL frame.
        const auto now = steadyNowNs();
        if (m_latchedPlaneCount > 0 && !m_directBufHoldTimedOut) {
            if (m_directBufHoldStartNs.count() == 0) {
                m_directBufHoldStartNs = now;
            }
            const auto remaining = directHoldRemaining(now - m_directBufHoldStartNs);
            if (remaining.count() > 0) {
                m_waitingForDirectBufRelease = true;
                if (!m_directHoldFallbackTimer.isActive()) {
                    m_directHoldFallbackTimer.start(remaining);
                }
                return MultiPlaneResult::HoldTransient;
            }
        }
        m_waitingForDirectBufRelease = true;
        return fallbackGl(notReadyReason);
    }
    m_waitingForDirectBufRelease = false;
    m_directBufHoldStartNs = std::chrono::nanoseconds::zero();
    m_directBufHoldTimedOut = false;
    m_directHoldFallbackTimer.stop();

    ShwcPresentLayers batch{};
    batch.layer_count = planeCount;
    batch.flags = 0;

    for (uint32_t p = 0; p < planeCount; ++p) {
        const MultiPlaneCandidate &cand = topToBottom[p];
        DirectBufEntry &entry = *entries[p];
        ShwcLayerDesc &desc = batch.layers[p];
        desc.buf_id = entry.bufId;
        desc.flags = (cand.opaque ? kPlaneFlagOpaque : 0u) | (reuseBuf[p] ? kPlaneFlagReuseBuf : 0u);
        desc.src_x = cand.srcRect.x();
        desc.src_y = cand.srcRect.y();
        desc.src_w = cand.srcRect.width();
        desc.src_h = cand.srcRect.height();
        desc.dst_x = cand.dstRect.x();
        desc.dst_y = cand.dstRect.y();
        desc.dst_w = cand.dstRect.width();
        desc.dst_h = cand.dstRect.height();
        desc.alpha = cand.alpha;
        desc.reserved = 0;

        if (!reuseBuf[p]) {
            const QRegion surfDmg = cand.surfaceItem->damage();
            if (!surfDmg.isEmpty() && surfDmg != KWin::infiniteRegion()) {
                const QSizeF surfSize = cand.surfaceItem->size();
                if (surfSize.width() > 0.0 && surfSize.height() > 0.0) {
                    const QRect lb = surfDmg.boundingRect();
                    const double sx = cand.srcBox.width() / surfSize.width();
                    const double sy = cand.srcBox.height() / surfSize.height();
                    const QRect bufDmg = QRectF(cand.srcBox.x() + lb.x() * sx,
                                                cand.srcBox.y() + lb.y() * sy,
                                                lb.width() * sx,
                                                lb.height() * sy)
                                             .toAlignedRect()
                                             .intersected(cand.srcRect);
                    if (!bufDmg.isEmpty()) {
                        desc.dmg_x = bufDmg.x();
                        desc.dmg_y = bufDmg.y();
                        desc.dmg_w = bufDmg.width();
                        desc.dmg_h = bufDmg.height();
                    }
                }
            }
            cand.buffer->ref();
            entry.inFlightRef = cand.buffer;
            entry.inFlightCount++;
            if (!entry.inFlightReleasePoint) {
                entry.inFlightReleasePoint = cand.surfaceItem->bufferReleasePoint();
            }
            cand.surfaceItem->destroyPixmap();
        }
        cand.surfaceItem->resetDamage();
        m_latchedPlaneBufIds[p] = entry.bufId;
    }
    for (uint32_t p = planeCount; p < kMaxDirectPlanes; ++p) {
        m_latchedPlaneBufIds[p] = 0;
    }
    m_latchedPlaneCount = planeCount;

    markSwapchainSlotsFullDirty();
    m_pendingPresentSlot = -1;
    m_pendingDirectBufId = 0;
    m_pendingRenderFence.reset();
    m_currentSlotIndex = -1;
    m_pendingMultiPlane = batch;
    m_hasPendingMultiPlane = true;

    if (m_loggedMultiPlaneCount != planeCount) {
        m_loggedMultiPlaneCount = planeCount;
        qInfo("MojitoHwcEglLayer: multi-plane direct scanout active (%u planes: p0=%dx%d@%d,%d%s)",
              planeCount,
              batch.layers[0].dst_w, batch.layers[0].dst_h,
              batch.layers[0].dst_x, batch.layers[0].dst_y,
              (batch.layers[0].flags & kPlaneFlagOpaque) ? " opaque" : " alpha");
    }
    return MultiPlaneResult::Ready;
}

void MojitoHwcEglLayer::resetSwapchain()
{
    clearDirectCache(false);
    if (m_backend->openglContext()) {
        m_backend->makeCurrent();
        // Drain any in-flight GPU work and retire deferred wl_shm pins before
        // tearing down swapchain FBOs/textures/packBuffer or unmapping SHM slots.
        glFinish();
        m_backend->retireDeferredBuffers(KWin::FileDescriptor{}, /*alreadySynced=*/true);
    }
    (void)takeCapturedNativeFence();
    m_packBuffer.reset();
    m_currentTexture.reset();
    m_pendingRenderFence.reset();
    m_pendingPresentSlot = -1;
    m_pendingDirectBufId = 0;
    m_hasPendingMultiPlane = false;
    m_pendingMultiPlane = {};
    m_pendingDamageRect = QRect();
    m_pendingDamage = {};
    m_lastFrameDirtyRegion = QRegion();
    m_currentSlotIndex = -1;
    m_lastPresentedSlot = -1;
    m_waitingForSlotRelease = false;
    m_skippedFrameDueToSlotBusy = false;
    m_swapchainActive = false;
    m_stagingMode = false;
    m_gpuCopy = false;
    m_slotCount = 0;
    m_swapchainSize = QSize();

    for (auto &slot : m_slots) {
        slot.framebuffer.reset();
        slot.texture.reset();
        slot.releaseFenceFd.reset();
        slot.pendingDamage = QRegion();
        if (slot.shmPtr && slot.shmPtr != MAP_FAILED && slot.shmSize > 0) {
            ::munmap(slot.shmPtr, slot.shmSize);
        }
        slot.isCpuShm = false;
        slot.shmPtr = nullptr;
        slot.shmSize = 0;
        slot.strideBytes = 0;
        slot.offsetBytes = 0;
        slot.drmModifier = 0;
        slot.valid = false;
        slot.inFlightToAndroid = false;
    }
    releaseDummyTarget();
}

bool MojitoHwcEglLayer::importSwapchain(const ShwcSwapchainInit &init, const int slotFds[kMaxSwapchainSlots])
{
    m_backend->makeCurrent();
    resetSwapchain();

    if (init.width == 0 || init.height == 0 || init.slot_count == 0 || init.slot_count > kMaxSwapchainSlots) {
        qWarning("MojitoHwcEglLayer: invalid swapchain params %ux%u slots=%u",
                 init.width, init.height, init.slot_count);
        return false;
    }

    const uint32_t drmFormat = init.drm_format != 0 ? init.drm_format : DRM_FORMAT_XBGR8888;
    const QSize size(static_cast<int>(init.width), static_cast<int>(init.height));
    const bool cpuShm = (init.slot_descs[0].drm_modifier == kDrmModCpuShm);
    const bool gpuCopy = (init.slot_descs[0].drm_modifier == kDrmModGpuCopy);
    const bool ubwc = isCompressedDesktop(init, m_backend->backend()->hasGpuTransport());
    const bool kgsl = gpuCopy || ubwc;
    if (kgsl) {
        const auto renderer = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
        auto *display = m_backend->eglDisplayObject();
        if (!display || !renderer || !std::strstr(renderer, "zink") || !std::strstr(renderer, "830")
            || drmFormat != DRM_FORMAT_ABGR8888
            || !epoxy_has_egl_extension(display->handle(), "EGL_EXT_image_dma_buf_import")
            || !epoxy_has_egl_extension(display->handle(), "EGL_ANDROID_native_fence_sync")) {
            return false;
        }
    }

    for (uint32_t i = 0; i < init.slot_count; ++i) {
        if (slotFds[i] < 0) {
            qWarning("MojitoHwcEglLayer: slot %u has invalid fd", i);
            resetSwapchain();
            return false;
        }
        if (gpuCopy) {
            // Older Android peers allocated only the visible rows. Turnip
            // resolves the last 16x4 block in full even with a partial clip.
            const auto &desc = init.slot_descs[i];
            const uint64_t rows = (uint64_t(init.height) + 3) & ~uint64_t(3);
            struct stat st {};
            if (desc.drm_modifier != kDrmModGpuCopy || desc.offset_bytes != 0 ||
                desc.stride_bytes < uint64_t(init.width) * 4 || desc.stride_bytes % 64 ||
                ::fstat(slotFds[i], &st) != 0 || st.st_size < 0 ||
                uint64_t(st.st_size) < rows * desc.stride_bytes) {
                qWarning("MojitoHwcEglLayer: invalid linear storage for slot %u (%ux%u, pitch %u)",
                         i, init.width, init.height, desc.stride_bytes);
                resetSwapchain();
                return false;
            }
        }

        std::shared_ptr<KWin::GLTexture> tex;
        void *shmPtr = nullptr;
        size_t shmSize = 0;

        if (cpuShm) {
            const uint32_t stride = init.slot_descs[i].stride_bytes;
            if (stride < init.width * 4u || (stride % 4u) != 0u) {
                qWarning("MojitoHwcEglLayer: invalid CPU-SHM stride %u for width %u slot %u",
                         stride, init.width, i);
                resetSwapchain();
                return false;
            }
            shmSize = static_cast<size_t>(stride) * static_cast<size_t>(init.height);
            shmPtr = ::mmap(nullptr, shmSize, PROT_READ | PROT_WRITE, MAP_SHARED,
                            slotFds[i], static_cast<off_t>(init.slot_descs[i].offset_bytes));
            if (shmPtr == MAP_FAILED) {
                qWarning("MojitoHwcEglLayer: mmap failed for CPU-SHM slot %u (%zu bytes): %s",
                         i, shmSize, std::strerror(errno));
                shmPtr = nullptr;
                resetSwapchain();
                return false;
            }
            tex = KWin::GLTexture::allocate(GL_RGBA8, size);
            if (!tex) {
                qWarning("MojitoHwcEglLayer: GLTexture::allocate failed for CPU-SHM slot %u (%dx%d)",
                         i, size.width(), size.height());
                ::munmap(shmPtr, shmSize);
                resetSwapchain();
                return false;
            }
            // Match top-down memory layout (GL row 0 == screen top row 0) so glReadPixels writes
            // directly into the SHM buffer without CPU row inversion.
            tex->setContentTransform(KWin::OutputTransform::FlipY);
        } else {
            const int dupFd = ::fcntl(slotFds[i], F_DUPFD_CLOEXEC, 0);
            if (dupFd < 0) {
                qWarning("MojitoHwcEglLayer: fcntl(F_DUPFD_CLOEXEC) failed for slot %u: %s", i, std::strerror(errno));
                resetSwapchain();
                return false;
            }

            KWin::DmaBufAttributes attrs;
            attrs.planeCount = 1;
            attrs.width = size.width();
            attrs.height = size.height();
            attrs.format = drmFormat;
            attrs.modifier = gpuCopy ? DRM_FORMAT_MOD_LINEAR : init.slot_descs[i].drm_modifier;
            attrs.offset[0] = init.slot_descs[i].offset_bytes;
            attrs.pitch[0] = init.slot_descs[i].stride_bytes;
            attrs.fd[0] = KWin::FileDescriptor(dupFd);

            // Check metadata, complete tile rows and real DMA-BUF storage
            // before importing. A mixed ring must be rejected as a unit.
            if (ubwc && (attrs.modifier != kQcomCompressed || !kgslImportLayout(attrs))) {
                qWarning("MojitoHwcEglLayer: invalid compressed storage for slot %u", i);
                resetSwapchain();
                return false;
            }
            tex = m_backend->importDmaBufAsTexture(attrs);
            if (!tex) {
                qWarning("MojitoHwcEglLayer: importDmaBufAsTexture failed for slot %u (fmt=0x%x mod=0x%llx)",
                         i, drmFormat, static_cast<unsigned long long>(init.slot_descs[i].drm_modifier));
                resetSwapchain();
                return false;
            }
            if (kgsl) {
                tex->setContentTransform(KWin::OutputTransform::FlipY);
            }
        }

        auto fbo = std::make_unique<KWin::GLFramebuffer>(tex.get());
        if (!fbo->valid()) {
            qWarning("MojitoHwcEglLayer: GLFramebuffer invalid for slot %u (fmt=0x%x mod=0x%llx)",
                     i, drmFormat, static_cast<unsigned long long>(init.slot_descs[i].drm_modifier));
            fbo.reset();
            if (shmPtr) {
                ::munmap(shmPtr, shmSize);
            }
            resetSwapchain();
            return false;
        }

        SwapchainSlot &slot = m_slots[i];
        slot.strideBytes = init.slot_descs[i].stride_bytes;
        slot.offsetBytes = init.slot_descs[i].offset_bytes;
        slot.drmModifier = init.slot_descs[i].drm_modifier;
        slot.isCpuShm = cpuShm;
        slot.shmPtr = shmPtr;
        slot.shmSize = shmSize;
        slot.texture = std::move(tex);
        slot.framebuffer = std::move(fbo);
        slot.pendingDamage = KWin::infiniteRegion();
        slot.valid = true;
        slot.inFlightToAndroid = false;
    }

    m_slotCount = init.slot_count;
    m_swapchainSize = size;
    m_swapchainActive = true;
    m_stagingMode = cpuShm || kgsl;
    m_gpuCopy = kgsl;
    if (cpuShm) {
        const auto renderer = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
        if (renderer && std::strstr(renderer, "zink") && epoxy_is_desktop_gl()
            && epoxy_has_gl_extension("GL_ARB_buffer_storage")) {
            m_packBuffer = std::make_unique<ShmPackBuffer>(m_slots[0].shmSize);
        }
    }
    if (m_stagingMode) {
        m_directScanoutEnabled = false;
        m_multiPlaneEnabled = false;
    }
    m_lastPresentedSlot = -1;
    scheduleFullRepaint();
    qInfo("MojitoHwcEglLayer: imported %u %s swapchain slots (%dx%d fmt=0x%x mod=0x%llx stride=%u)",
          m_slotCount, cpuShm ? "CPU-SHM" : gpuCopy ? "KGSL linear" : ubwc ? "KGSL UBWC" : "dmabuf",
          size.width(), size.height(), drmFormat,
          static_cast<unsigned long long>(init.slot_descs[0].drm_modifier), init.slot_descs[0].stride_bytes);
    return true;
}

void MojitoHwcEglLayer::releaseSlot(uint32_t slotIndex, KWin::FileDescriptor &&releaseFenceFd)
{
    if (slotIndex >= m_slotCount || !m_slots[slotIndex].valid) {
        return;
    }

    m_slots[slotIndex].releaseFenceFd = std::move(releaseFenceFd);
    m_slots[slotIndex].inFlightToAndroid = false;

    if (m_waitingForSlotRelease) {
        m_waitingForSlotRelease = false;
        if (m_skippedFrameDueToSlotBusy) {
            m_skippedFrameDueToSlotBusy = false;
            if (m_stagingMode) {
                if (!m_lastFrameDirtyRegion.isEmpty() && m_lastFrameDirtyRegion != KWin::infiniteRegion()) {
                    addRepaint(m_lastFrameDirtyRegion);
                }
                if (m_output && m_output->renderLoop()) {
                    m_output->renderLoop()->scheduleRepaint();
                }
            } else {
                addRepaint(KWin::infiniteRegion());
            }
        } else if (m_output && m_output->renderLoop()) {
            m_output->renderLoop()->scheduleRepaint();
        }
    }
}

void MojitoHwcEglLayer::scheduleFullRepaint()
{
    for (uint32_t i = 0; i < m_slotCount; ++i) {
        if (m_slots[i].valid) {
            m_slots[i].pendingDamage = KWin::infiniteRegion();
        }
    }
    m_dummyNeedsFullRepaint = true;
    addRepaint(KWin::infiniteRegion());
}

int MojitoHwcEglLayer::pickFreeSlotIndex() const
{
    if (!m_swapchainActive || m_slotCount == 0) {
        return -1;
    }
    // Both staging paths have a separate local AHB ring. Reusing the most
    // recent slot avoids repainting up to four frames of accumulated damage.
    if (m_stagingMode && m_lastPresentedSlot >= 0
        && static_cast<uint32_t>(m_lastPresentedSlot) < m_slotCount
        && m_slots[m_lastPresentedSlot].valid
        && !m_slots[m_lastPresentedSlot].inFlightToAndroid) {
        return m_lastPresentedSlot;
    }
    for (uint32_t step = 1; step <= m_slotCount; ++step) {
        const uint32_t idx = (static_cast<uint32_t>(m_lastPresentedSlot + 1) + step - 1) % m_slotCount;
        if (m_slots[idx].valid && !m_slots[idx].inFlightToAndroid) {
            return static_cast<int>(idx);
        }
    }
    return -1;
}

bool MojitoHwcEglLayer::gpuWaitFenceFd(KWin::FileDescriptor &&fenceFd)
{
    if (!fenceFd.isValid()) {
        return true;
    }
    KWin::EglDisplay *display = m_backend->eglDisplayObject();
    if (display) {
        const EGLint attribs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fenceFd.get(), EGL_NONE};
        EGLSyncKHR sync = eglCreateSyncKHR(display->handle(), EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
        if (sync != EGL_NO_SYNC_KHR) {
            fenceFd.take();
            const bool waited = eglWaitSyncKHR(display->handle(), sync, 0) == EGL_TRUE
                || eglClientWaitSyncKHR(display->handle(), sync, 0, 500'000'000ULL) == EGL_CONDITION_SATISFIED_KHR;
            eglDestroySyncKHR(display->handle(), sync);
            return waited;
        }
    }
    // Failed imports leave ownership with us. Never overwrite an image that
    // Android might still be reading, even if this means falling back to SHM.
    pollfd fence{fenceFd.get(), POLLIN, 0};
    const bool ready = ::poll(&fence, 1, 500) == 1 && (fence.revents & POLLIN);
    fenceFd.reset();
    return ready;
}

std::optional<KWin::OutputLayerBeginFrameInfo> MojitoHwcEglLayer::doBeginFrame()
{
    m_pendingDirectBufId = 0;
    m_hasPendingMultiPlane = false;

    // Fast path (P1): try multi-plane zero-copy direct scanout BEFORE touching EGL/Zink at all.
    // Disabled in staging/CPU-SHM/virtual-DRM mode (zero guest dmabufs cross SELinux domains).
    if (!m_stagingMode && m_directScanoutEnabled && m_multiPlaneEnabled
        && m_backend && m_backend->drmDevice()
        && m_backend->backend() && !m_backend->backend()->isVirtualDrmDevice()) {
        const MultiPlaneResult mpRes = tryPrepareMultiPlaneScanout();
        if (mpRes == MultiPlaneResult::Ready || mpRes == MultiPlaneResult::HoldTransient) {
            return std::nullopt;
        }
        probeVisibleVideoSurfaces();
    }

    m_backend->makeCurrent();

    const QSize nativeSize = m_output->modeSize();
    auto *mojitoOutput = static_cast<MojitoHwcOutput *>(m_output);
    const bool visible = !mojitoOutput->isInhibitedByVisibility() && mojitoOutput->queryDisplayVisible();

    if (m_swapchainActive && visible && m_swapchainSize == nativeSize) {
        const int idx = pickFreeSlotIndex();
        if (idx >= 0) {
            SwapchainSlot &slot = m_slots[idx];
            if (!slot.isCpuShm && !gpuWaitFenceFd(std::move(slot.releaseFenceFd))) {
                slot.inFlightToAndroid = true;
                if (m_gpuCopy) {
                    m_backend->backend()->rejectGpuCopy();
                }
                return std::nullopt;
            } else if (slot.isCpuShm) {
                slot.releaseFenceFd.reset();
            }

            m_currentSlotIndex = idx;
            m_currentTexture = slot.texture;
            m_skippedFrameDueToSlotBusy = false;

            if (!slot.isCpuShm) {
                KWin::EglDisplay *dpy = m_backend->eglDisplayObject();
                beginNativeFenceCapture(dpy ? dpy->handle() : EGL_NO_DISPLAY);
            }

            return KWin::OutputLayerBeginFrameInfo{
                .renderTarget = KWin::RenderTarget(slot.framebuffer.get()),
                .repaint = slot.pendingDamage,
            };
        }
        // All swapchain slots are transiently in flight to SurfaceFlinger.
        // Skip GPU rendering completely instead of wasting a full-screen dummy FBO pass.
        // In CPU-SHM mode, accumulate the bounded dirty region instead of marking every slot
        // infiniteRegion() — otherwise a single transient slot-busy skip during window drag
        // triggers 4 consecutive full-screen 3840x2560 glReadPixels stalls (~200-400ms stutter).
        m_waitingForSlotRelease = true;
        m_skippedFrameDueToSlotBusy = true;
        m_slotBusySkipCount++;
        m_currentSlotIndex = -1;
        m_pendingPresentSlot = -1;
        m_pendingRenderFence.reset();
        const QRegion infinite(KWin::infiniteRegion());
        QRegion skipDamage = infinite;
        if (m_stagingMode) {
            const QRegion layerRepaint = repaints();
            if (!layerRepaint.isEmpty()) {
                skipDamage = layerRepaint;
            } else if (!m_lastFrameDirtyRegion.isEmpty() && m_lastFrameDirtyRegion != infinite) {
                skipDamage = QRegion(m_lastFrameDirtyRegion.boundingRect().adjusted(-96, -96, 96, 96));
            }
        }
        for (uint32_t i = 0; i < m_slotCount; ++i) {
            if (m_slots[i].valid) {
                if (skipDamage == infinite) {
                    m_slots[i].pendingDamage = infinite;
                } else if (m_slots[i].pendingDamage != infinite) {
                    m_slots[i].pendingDamage += skipDamage;
                }
            }
        }
        return std::nullopt;
    }

    m_currentSlotIndex = -1;
    if (!ensureDummyTarget(nativeSize)) {
        return std::nullopt;
    }

    m_currentTexture = m_dummyTexture;

    const QRegion repaint = m_dummyNeedsFullRepaint ? KWin::infiniteRegion() : QRegion();
    m_dummyNeedsFullRepaint = false;

    return KWin::OutputLayerBeginFrameInfo{
        .renderTarget = KWin::RenderTarget(m_dummyFramebuffer.get()),
        .repaint = repaint,
    };
}

bool MojitoHwcEglLayer::doEndFrame(const QRegion &renderedRegion, const QRegion &damagedRegion, KWin::OutputFrame *frame)
{
    (void)frame;

    if (m_currentSlotIndex >= 0 && m_currentSlotIndex < static_cast<int>(m_slotCount)) {
        SwapchainSlot &slot = m_slots[m_currentSlotIndex];
        const QRegion infinite(KWin::infiniteRegion());
        const QRegion priorPending = slot.pendingDamage;
        const QRegion totalDirty = (renderedRegion == infinite || damagedRegion == infinite)
            ? infinite
            : (renderedRegion | damagedRegion);
        if (totalDirty != infinite && !totalDirty.isEmpty()) {
            m_lastFrameDirtyRegion = totalDirty;
        }
        const QRegion otherDirty = (priorPending == infinite)
            ? damagedRegion
            : ((totalDirty == infinite) ? infinite : (damagedRegion | (renderedRegion - priorPending)));

        slot.pendingDamage = QRegion();
        for (uint32_t i = 0; i < m_slotCount; ++i) {
            if (static_cast<int>(i) != m_currentSlotIndex && m_slots[i].valid) {
                if (otherDirty == infinite) {
                    m_slots[i].pendingDamage = infinite;
                } else if (m_slots[i].pendingDamage != infinite) {
                    m_slots[i].pendingDamage += otherDirty;
                }
            }
        }

        const QRect fullRect(QPoint(0, 0), slot.framebuffer->size());
        QRegion physReadbackRegion;
        if (totalDirty == infinite || totalDirty.isEmpty()
            || (m_output && m_output->transform() != KWin::OutputTransform::Kind::Normal)) {
            m_pendingDamageRect = fullRect;
            physReadbackRegion = QRegion(fullRect);
        } else {
            const qreal scale = (m_output && m_output->scale() > 0.0) ? m_output->scale() : 1.0;
            for (const QRect &lr : totalDirty) {
                const QRectF scaled(lr.x() * scale,
                                    lr.y() * scale,
                                    lr.width() * scale,
                                    lr.height() * scale);
                const QRect aligned = scaled.toAlignedRect().intersected(fullRect);
                if (!aligned.isEmpty()) {
                    physReadbackRegion += aligned;
                }
            }
            m_pendingDamageRect = physReadbackRegion.boundingRect().intersected(fullRect);
            if (m_pendingDamageRect.isEmpty()) {
                m_pendingDamageRect = fullRect;
                physReadbackRegion = QRegion(fullRect);
            }
        }

        m_pendingDamage = physReadbackRegion;
        if (slot.isCpuShm) {
            readbackFramebufferRegionToShm(slot.framebuffer.get(),
                                           slot.shmPtr,
                                           slot.shmSize,
                                           slot.strideBytes,
                                           slot.framebuffer->size(),
                                           physReadbackRegion,
                                           m_pendingDamageRect, m_packBuffer.get());
            m_pendingRenderFence.reset();
            m_backend->retireDeferredBuffers(m_pendingRenderFence, true);
        } else {
            // Reuse the native fence already flushed by KWin::ItemRendererOpenGL::endFrame()
            // on both direct-plane (kDrmModGpuCopy) and DRM swapchains to avoid a redundant
            // second eglCreateSyncKHR + glFlush + vkQueueSubmit per frame.
            bool syncedCpu = false;
            KWin::FileDescriptor capturedFence = takeCapturedNativeFence();
            if (capturedFence.isValid()) {
                m_pendingRenderFence = std::move(capturedFence);
            } else {
                KWin::EGLNativeFence renderFence(m_backend->eglDisplayObject());
                if (renderFence.isValid()) {
                    m_pendingRenderFence = renderFence.takeFileDescriptor();
                } else {
                    m_pendingRenderFence.reset();
                    // Without a native fence Android must see completed draws.
                    glFinish();
                    syncedCpu = true;
                }
            }
            m_backend->retireDeferredBuffers(m_pendingRenderFence, syncedCpu);
        }

        m_pendingPresentSlot = m_currentSlotIndex;
        m_currentSlotIndex = -1;
    } else {
        if (m_swapchainActive) {
            const QRegion infinite(KWin::infiniteRegion());
            const QRegion totalDirty = (renderedRegion == infinite || damagedRegion == infinite)
                ? infinite
                : (renderedRegion | damagedRegion);
            for (uint32_t i = 0; i < m_slotCount; ++i) {
                if (m_slots[i].valid) {
                    if (totalDirty == infinite) {
                        m_slots[i].pendingDamage = infinite;
                    } else if (m_slots[i].pendingDamage != infinite) {
                        m_slots[i].pendingDamage += totalDirty;
                    }
                }
            }
        }
        m_pendingPresentSlot = -1;
        m_pendingRenderFence.reset();
        KWin::FileDescriptor dummyFence = takeCapturedNativeFence();
        m_backend->retireDeferredBuffers(dummyFence, !m_backend->isHardwareGpu());
    }

    return true;
}

bool MojitoHwcEglLayer::consumePendingPresent(uint32_t &slotIndexOut, QRegion &damageOut, KWin::FileDescriptor &renderFenceOut)
{
    if (m_pendingPresentSlot < 0 || m_pendingPresentSlot >= static_cast<int>(m_slotCount)) {
        return false;
    }

    const uint32_t idx = static_cast<uint32_t>(m_pendingPresentSlot);
    m_pendingPresentSlot = -1;

    m_slots[idx].inFlightToAndroid = true;
    m_lastPresentedSlot = static_cast<int>(idx);
    if (m_latchedPlaneCount != 0 || m_loggedMultiPlaneCount != 0) {
        m_latchedPlaneCount = 0;
        m_latchedPlaneBufIds.fill(0);
        if (m_loggedMultiPlaneCount != 0) {
            m_loggedMultiPlaneCount = 0;
            qInfo("MojitoHwcEglLayer: multi-plane direct scanout -> GL fallback (reason=%s)",
                  m_lastMultiPlaneFallbackReason ? m_lastMultiPlaneFallbackReason : "unknown");
        }
    }

    slotIndexOut = idx;
    damageOut = m_pendingDamage;
    renderFenceOut = std::move(m_pendingRenderFence);
    return true;
}

void MojitoHwcEglLayer::rollbackPendingPresent(uint32_t slotIndex)
{
    if (slotIndex < m_slotCount) {
        m_slots[slotIndex].inFlightToAndroid = false;
        m_slots[slotIndex].pendingDamage = KWin::infiniteRegion();
    }
    m_waitingForSlotRelease = false;
}

bool MojitoHwcEglLayer::consumePendingDirectPresent(uint32_t &bufIdOut, QRect &damageOut)
{
    if (m_pendingDirectBufId == 0) {
        return false;
    }
    bufIdOut = std::exchange(m_pendingDirectBufId, 0u);
    damageOut = m_pendingDamageRect;
    return true;
}

bool MojitoHwcEglLayer::consumePendingMultiPlanePresent(ShwcPresentLayers &layersOut)
{
    if (!m_hasPendingMultiPlane) {
        return false;
    }
    m_hasPendingMultiPlane = false;
    layersOut = m_pendingMultiPlane;
    return true;
}

void MojitoHwcEglLayer::rollbackPendingMultiPlane(const ShwcPresentLayers &layers)
{
    const uint32_t count = std::min(layers.layer_count, kMaxDirectPlanes);
    for (uint32_t p = 0; p < count; ++p) {
        if ((layers.layers[p].flags & kPlaneFlagReuseBuf) == 0u && layers.layers[p].buf_id != 0) {
            releaseDirectBuf(layers.layers[p].buf_id, KWin::FileDescriptor{});
        }
    }
    m_latchedPlaneCount = 0;
    m_latchedPlaneBufIds.fill(0);
}

uint64_t MojitoHwcEglLayer::takeSlotBusySkipCount()
{
    const uint64_t skips = m_slotBusySkipCount;
    m_slotBusySkipCount = 0;
    return skips;
}

// -----------------------------------------------------------------------------
// MojitoHwcCursorLayer (P2 Hardware Cursor Plane)
// -----------------------------------------------------------------------------

MojitoHwcCursorLayer::MojitoHwcCursorLayer(KWin::Output *output, MojitoHwcEglBackend *backend)
    : KWin::OutputLayer(output)
    , m_backend(backend)
{
    bool valid = false;
    const int envVal = qEnvironmentVariableIntValue("MOJITO_HWC_HW_CURSOR", &valid);
    m_hwCursorEnabled = !(valid && envVal == 0);
    m_cursorMoveTimer.setSingleShot(true);
    m_cursorMoveTimer.setTimerType(Qt::PreciseTimer);
    QObject::connect(&m_cursorMoveTimer, &QTimer::timeout, this, &MojitoHwcCursorLayer::flushDeferredCursorMove);
}

MojitoHwcCursorLayer::~MojitoHwcCursorLayer()
{
    m_cursorMoveTimer.stop();
    if (m_backend && m_backend->openglContext()) {
        m_backend->makeCurrent();
    }
    resetCursorSwapchain();
}

QList<QSize> MojitoHwcCursorLayer::recommendedSizes() const
{
    return {m_cursorSize};
}

KWin::DrmDevice *MojitoHwcCursorLayer::scanoutDevice() const
{
    if (!m_backend || !m_backend->backend() || m_backend->backend()->isVirtualDrmDevice()) {
        return nullptr;
    }
    return m_backend->drmDevice();
}

QHash<uint32_t, QList<uint64_t>> MojitoHwcCursorLayer::supportedDrmFormats() const
{
    if (!scanoutDevice()) {
        return {};
    }
    return {
        {DRM_FORMAT_ABGR8888, {DRM_FORMAT_MOD_LINEAR}},
    };
}

void MojitoHwcCursorLayer::resetCursorSwapchain()
{
    const bool wasActive = m_active;
    if (m_backend && m_backend->openglContext()) {
        m_backend->makeCurrent();
        glFinish();
    }
    m_active = false;
    m_slotCount = 0;
    m_currentSlotIndex = -1;
    m_lastPresentedSlot = -1;
    m_pendingSlot = -1;
    m_hasPendingBuffer = false;
    m_pendingRenderFence.reset();
    m_lastSentVisible = false;
    m_hasDeferredPos = false;
    m_lastPosSendTime = {};
    m_cursorMoveTimer.stop();
    setEnabled(false);

    for (auto &slot : m_slots) {
        slot.framebuffer.reset();
        slot.texture.reset();
        slot.releaseFenceFd.reset();
        slot.pendingDamage = QRegion();
        if (slot.shmPtr && slot.shmPtr != MAP_FAILED && slot.shmSize > 0) {
            ::munmap(slot.shmPtr, slot.shmSize);
        }
        slot.isCpuShm = false;
        slot.shmPtr = nullptr;
        slot.shmSize = 0;
        slot.strideBytes = 0;
        slot.offsetBytes = 0;
        slot.drmModifier = 0;
        slot.valid = false;
        slot.inFlightToAndroid = false;
    }

    if (wasActive && KWin::kwinApp() && !KWin::kwinApp()->isTerminating()) {
        QMetaObject::invokeMethod(this, []() {
            if (auto *cursors = KWin::Cursors::self()) {
                Q_EMIT cursors->currentCursorChanged(cursors->currentCursor());
            }
        }, Qt::QueuedConnection);
    }
}

void MojitoHwcCursorLayer::invalidateForGeometryChange()
{
    m_cursorMoveTimer.stop();
    m_hasDeferredPos = false;
    m_lastSentVisible = false;
    m_lastSentPos = QPoint();
    m_lastPosSendTime = {};

    if (m_active && KWin::kwinApp() && !KWin::kwinApp()->isTerminating()) {
        QMetaObject::invokeMethod(this, []() {
            if (auto *cursors = KWin::Cursors::self()) {
                Q_EMIT cursors->currentCursorChanged(cursors->currentCursor());
            }
        }, Qt::QueuedConnection);
    }
}

bool MojitoHwcCursorLayer::importCursorSwapchain(const ShwcCursorInit &init, const int slotFds[kMaxCursorSlots])
{
    if (!m_hwCursorEnabled || !m_backend) {
        return false;
    }
    m_backend->makeCurrent();
    resetCursorSwapchain();

    if (init.width == 0 || init.height == 0 || init.slot_count < 2 || init.slot_count > kMaxCursorSlots) {
        qWarning("MojitoHwcCursorLayer: invalid cursor swapchain %ux%u slots=%u",
                 init.width, init.height, init.slot_count);
        return false;
    }

    const uint32_t drmFormat = init.drm_format != 0 ? init.drm_format : DRM_FORMAT_ABGR8888;
    const QSize size(static_cast<int>(init.width), static_cast<int>(init.height));
    const bool cpuShm = (init.slot_descs[0].drm_modifier == kDrmModCpuShm);

    for (uint32_t i = 0; i < init.slot_count; ++i) {
        if (slotFds[i] < 0) {
            resetCursorSwapchain();
            return false;
        }
        std::shared_ptr<KWin::GLTexture> tex;
        void *shmPtr = nullptr;
        size_t shmSize = 0;

        if (cpuShm) {
            const uint32_t stride = init.slot_descs[i].stride_bytes;
            if (stride < init.width * 4u || (stride % 4u) != 0u) {
                resetCursorSwapchain();
                return false;
            }
            shmSize = static_cast<size_t>(stride) * static_cast<size_t>(init.height);
            shmPtr = ::mmap(nullptr, shmSize, PROT_READ | PROT_WRITE, MAP_SHARED,
                            slotFds[i], static_cast<off_t>(init.slot_descs[i].offset_bytes));
            if (shmPtr == MAP_FAILED) {
                shmPtr = nullptr;
                resetCursorSwapchain();
                return false;
            }
            tex = KWin::GLTexture::allocate(GL_RGBA8, size);
            if (!tex) {
                ::munmap(shmPtr, shmSize);
                resetCursorSwapchain();
                return false;
            }
            tex->setContentTransform(KWin::OutputTransform::FlipY);
        } else {
            const int dupFd = ::fcntl(slotFds[i], F_DUPFD_CLOEXEC, 0);
            if (dupFd < 0) {
                resetCursorSwapchain();
                return false;
            }
            KWin::DmaBufAttributes attrs;
            attrs.planeCount = 1;
            attrs.width = size.width();
            attrs.height = size.height();
            attrs.format = drmFormat;
            attrs.modifier = init.slot_descs[i].drm_modifier;
            attrs.offset[0] = init.slot_descs[i].offset_bytes;
            attrs.pitch[0] = init.slot_descs[i].stride_bytes;
            attrs.fd[0] = KWin::FileDescriptor(dupFd);

            tex = m_backend->importDmaBufAsTexture(attrs);
            if (!tex) {
                qWarning("MojitoHwcCursorLayer: importDmaBufAsTexture failed for cursor slot %u", i);
                resetCursorSwapchain();
                return false;
            }
        }
        auto fbo = std::make_unique<KWin::GLFramebuffer>(tex.get());
        if (!fbo->valid()) {
            qWarning("MojitoHwcCursorLayer: invalid GLFramebuffer for cursor slot %u", i);
            fbo.reset();
            if (shmPtr) {
                ::munmap(shmPtr, shmSize);
            }
            resetCursorSwapchain();
            return false;
        }

        SwapchainSlot &slot = m_slots[i];
        slot.strideBytes = init.slot_descs[i].stride_bytes;
        slot.offsetBytes = init.slot_descs[i].offset_bytes;
        slot.drmModifier = init.slot_descs[i].drm_modifier;
        slot.isCpuShm = cpuShm;
        slot.shmPtr = shmPtr;
        slot.shmSize = shmSize;
        slot.texture = std::move(tex);
        slot.framebuffer = std::move(fbo);
        slot.valid = true;
        slot.inFlightToAndroid = false;
    }

    m_cursorSize = size;
    m_slotCount = init.slot_count;
    m_active = true;
    m_lastPresentedSlot = -1;
    m_lastSentVisible = false;

    qInfo("MojitoHwcCursorLayer: imported %u %s hardware cursor slots (%dx%d fmt=0x%x stride=%u)",
          m_slotCount, cpuShm ? "CPU-SHM" : "dmabuf", size.width(), size.height(), drmFormat, init.slot_descs[0].stride_bytes);

    // Promote any currently visible stationary cursor to the hardware plane immediately,
    // then schedule a lightweight primary repaint so even a static desktop promotes straight
    // to multi-plane direct scanout once cursorLayer->isEnabled() becomes true.
    QMetaObject::invokeMethod(this, [this]() {
        if (auto *cursors = KWin::Cursors::self()) {
            Q_EMIT cursors->currentCursorChanged(cursors->currentCursor());
        }
        if (m_output && m_output->renderLoop() && m_backend) {
            if (KWin::OutputLayer *primary = m_backend->primaryLayer(m_output)) {
                primary->addRepaint(QRect(0, 0, 1, 1));
                m_output->renderLoop()->scheduleRepaint();
            }
        }
    }, Qt::QueuedConnection);
    return true;
}

void MojitoHwcCursorLayer::releaseCursorSlot(uint32_t slotIndex, KWin::FileDescriptor &&releaseFenceFd)
{
    if (slotIndex >= m_slotCount || !m_slots[slotIndex].valid) {
        return;
    }
    m_slots[slotIndex].releaseFenceFd = std::move(releaseFenceFd);
    m_slots[slotIndex].inFlightToAndroid = false;
}

int MojitoHwcCursorLayer::pickFreeSlotIndex() const
{
    if (!m_active || m_slotCount == 0) {
        return -1;
    }
    for (uint32_t step = 1; step <= m_slotCount; ++step) {
        const uint32_t idx = (static_cast<uint32_t>(m_lastPresentedSlot + 1) + step - 1) % m_slotCount;
        if (m_slots[idx].valid && !m_slots[idx].inFlightToAndroid) {
            return static_cast<int>(idx);
        }
    }
    return -1;
}

void MojitoHwcCursorLayer::gpuWaitFenceFd(KWin::FileDescriptor &&fenceFd)
{
    if (!fenceFd.isValid()) {
        return;
    }
    KWin::EglDisplay *display = m_backend->eglDisplayObject();
    if (!display) {
        fenceFd.reset();
        return;
    }
    const EGLint attribs[] = {
        EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fenceFd.get(),
        EGL_NONE,
    };
    EGLSyncKHR sync = eglCreateSyncKHR(display->handle(), EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
    if (sync != EGL_NO_SYNC_KHR) {
        fenceFd.take();
        if (eglWaitSync(display->handle(), sync, 0) != EGL_TRUE) {
            eglClientWaitSyncKHR(display->handle(), sync, 0, 16'000'000ULL);
        }
        eglDestroySyncKHR(display->handle(), sync);
    } else {
        fenceFd.reset();
    }
}

std::optional<KWin::OutputLayerBeginFrameInfo> MojitoHwcCursorLayer::doBeginFrame()
{
    if (!m_hwCursorEnabled || !m_active || !m_output || !m_backend) {
        return std::nullopt;
    }
    auto *mojitoOutput = static_cast<MojitoHwcOutput *>(m_output);
    if (mojitoOutput->isInhibitedByVisibility() || !mojitoOutput->queryDisplayVisible()) {
        return std::nullopt;
    }
    const int idx = pickFreeSlotIndex();
    if (idx < 0) {
        return std::nullopt;
    }

    m_backend->makeCurrent();
    SwapchainSlot &slot = m_slots[idx];
    if (!slot.isCpuShm) {
        gpuWaitFenceFd(std::move(slot.releaseFenceFd));
    } else {
        slot.releaseFenceFd.reset();
    }

    m_currentSlotIndex = idx;
    if (!slot.isCpuShm) {
        KWin::EglDisplay *dpy = m_backend->eglDisplayObject();
        beginNativeFenceCapture(dpy ? dpy->handle() : EGL_NO_DISPLAY);
    }

    return KWin::OutputLayerBeginFrameInfo{
        .renderTarget = KWin::RenderTarget(slot.framebuffer.get()),
        .repaint = KWin::infiniteRegion(),
    };
}

bool MojitoHwcCursorLayer::doEndFrame(const QRegion &renderedRegion, const QRegion &damagedRegion, KWin::OutputFrame *frame)
{
    (void)renderedRegion;
    (void)damagedRegion;
    (void)frame;

    if (m_currentSlotIndex < 0 || m_currentSlotIndex >= static_cast<int>(m_slotCount)) {
        takeCapturedNativeFence();
        return false;
    }
    SwapchainSlot &slot = m_slots[m_currentSlotIndex];
    KWin::FileDescriptor fence;
    if (slot.isCpuShm) {
        readbackFramebufferToShm(slot.framebuffer.get(),
                                 slot.shmPtr,
                                 slot.shmSize,
                                 slot.strideBytes,
                                 slot.framebuffer->size(),
                                 QRect(QPoint(0, 0), slot.framebuffer->size()));
    } else {
        fence = takeCapturedNativeFence();
        if (!fence.isValid()) {
            KWin::EGLNativeFence fallback(m_backend->eglDisplayObject());
            if (fallback.isValid()) {
                fence = fallback.takeFileDescriptor();
            } else {
                glFlush();
            }
        }
    }
    m_pendingSlot = m_currentSlotIndex;
    m_pendingRenderFence = std::move(fence);
    m_hasPendingBuffer = true;
    m_currentSlotIndex = -1;
    return true;
}

std::chrono::nanoseconds MojitoHwcCursorLayer::cursorMovePaceInterval() const
{
    // Cap position-only SHWC_TYPE_CURSOR_UPDATE sends to ~4x display refresh
    // (clamped to 2..4 ms, i.e., 250..500 Hz) so high-rate 8 kHz mouse motion
    // cannot backpressure display.sock or SurfaceFlinger transactions while
    // keeping sub-frame cursor latency and zero stale resting position.
    constexpr std::chrono::nanoseconds kMinInterval = std::chrono::milliseconds(2);
    constexpr std::chrono::nanoseconds kMaxInterval = std::chrono::milliseconds(4);
    const uint32_t refreshMhz = m_output ? m_output->refreshRate() : 0u;
    if (refreshMhz == 0u) {
        return kMinInterval;
    }
    const auto periodNs = std::chrono::nanoseconds(1'000'000'000'000LL / static_cast<int64_t>(refreshMhz));
    return std::clamp(periodNs / 4, kMinInterval, kMaxInterval);
}

void MojitoHwcCursorLayer::flushDeferredCursorMove()
{
    if (!m_hasDeferredPos || !m_hwCursorEnabled || !m_active || !isEnabled()
        || !m_backend || !m_backend->backend()) {
        m_hasDeferredPos = false;
        return;
    }
    const QPoint pos = targetRect().topLeft();
    m_hasDeferredPos = false;
    if (m_lastSentVisible && m_lastSentPos == pos) {
        return;
    }
    if (m_backend->backend()->sendCursorUpdate(true, pos.x(), pos.y(), 0, false, KWin::FileDescriptor{})) {
        m_lastSentVisible = true;
        m_lastSentPos = pos;
        m_lastPosSendTime = std::chrono::steady_clock::now();
    }
}

bool MojitoHwcCursorLayer::updateCursor()
{
    if (!m_hwCursorEnabled || !m_active || !m_backend || !m_backend->backend()) {
        return false;
    }
    if (!isEnabled()) {
        m_cursorMoveTimer.stop();
        m_hasDeferredPos = false;
        if (m_lastSentVisible) {
            m_backend->backend()->sendCursorUpdate(false, 0, 0, 0, false, KWin::FileDescriptor{});
            m_lastSentVisible = false;
            m_lastPosSendTime = std::chrono::steady_clock::now();
        }
        m_hasPendingBuffer = false;
        m_pendingSlot = -1;
        m_pendingRenderFence.reset();
        return true;
    }

    const QPoint pos = targetRect().topLeft();
    if (m_hasPendingBuffer && m_pendingSlot >= 0 && m_pendingSlot < static_cast<int>(m_slotCount)) {
        m_cursorMoveTimer.stop();
        m_hasDeferredPos = false;
        const uint32_t slotIdx = static_cast<uint32_t>(m_pendingSlot);
        m_pendingSlot = -1;
        m_hasPendingBuffer = false;
        KWin::FileDescriptor fence = std::move(m_pendingRenderFence);
        if (!m_backend->backend()->sendCursorUpdate(true, pos.x(), pos.y(), slotIdx, true, std::move(fence))) {
            return false;
        }
        m_slots[slotIdx].inFlightToAndroid = true;
        m_lastPresentedSlot = static_cast<int>(slotIdx);
        m_lastSentVisible = true;
        m_lastSentPos = pos;
        m_lastPosSendTime = std::chrono::steady_clock::now();
        return true;
    }

    if (!m_lastSentVisible) {
        m_cursorMoveTimer.stop();
        m_hasDeferredPos = false;
        if (!m_backend->backend()->sendCursorUpdate(true, pos.x(), pos.y(), 0, false, KWin::FileDescriptor{})) {
            return false;
        }
        m_lastSentVisible = true;
        m_lastSentPos = pos;
        m_lastPosSendTime = std::chrono::steady_clock::now();
        return true;
    }

    if (m_lastSentPos != pos) {
        const auto now = std::chrono::steady_clock::now();
        const auto interval = cursorMovePaceInterval();
        const auto elapsed = (m_lastPosSendTime == std::chrono::steady_clock::time_point{})
            ? interval
            : std::chrono::duration_cast<std::chrono::nanoseconds>(now - m_lastPosSendTime);
        if (elapsed >= interval) {
            m_cursorMoveTimer.stop();
            m_hasDeferredPos = false;
            if (!m_backend->backend()->sendCursorUpdate(true, pos.x(), pos.y(), 0, false, KWin::FileDescriptor{})) {
                return false;
            }
            m_lastSentPos = pos;
            m_lastPosSendTime = now;
        } else {
            m_deferredPos = pos;
            m_hasDeferredPos = true;
            if (!m_cursorMoveTimer.isActive()) {
                const auto remainMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    (interval - elapsed) + std::chrono::nanoseconds(999'999LL)).count();
                m_cursorMoveTimer.start(static_cast<int>(std::max<int64_t>(1, remainMs)));
            }
        }
    }
    return true;
}

MojitoHwcEglBackend::MojitoHwcEglBackend(MojitoHwcBackend *backend)
    : KWin::AbstractEglBackend()
    , m_backend(backend)
{
}

MojitoHwcEglBackend::~MojitoHwcEglBackend()
{
    m_backend->clearEglBackend(this);
    if (openglContext()) {
        makeCurrent();
    }
    m_outputs.clear();
    m_upload.reset();
    m_backend->discardPendingOutputFrame();
    cleanup();
}

KWin::DrmDevice *MojitoHwcEglBackend::drmDevice() const
{
    return m_backend ? m_backend->drmDevice() : nullptr;
}

QHash<uint32_t, QList<uint64_t>> MojitoHwcEglBackend::supportedFormats() const
{
    if (!drmDevice()) {
        return {};
    }
    return KWin::AbstractEglBackend::supportedFormats();
}

MojitoHwcBackend *MojitoHwcEglBackend::backend() const
{
    return m_backend;
}

void MojitoHwcEglBackend::retireDeferredBuffers(const KWin::FileDescriptor &renderFence, bool alreadySynced)
{
    if (m_upload) {
        m_upload->retireDeferred(renderFence, alreadySynced);
    }
}

bool MojitoHwcEglBackend::initializeEgl()
{
    initClientExtensions();

    if (!m_backend->sceneEglDisplayObject()) {
        std::unique_ptr<KWin::EglDisplay> eglDisplay;

        if (m_backend->drmDevice() && hasClientExtension(QByteArrayLiteral("EGL_EXT_platform_base")) && hasClientExtension(QByteArrayLiteral("EGL_KHR_platform_gbm"))) {
            EGLDisplay rawDisplay = eglGetPlatformDisplayEXT(EGL_PLATFORM_GBM_KHR, m_backend->drmDevice()->gbmDevice(), nullptr);
            if (rawDisplay != EGL_NO_DISPLAY) {
                eglDisplay = KWin::EglDisplay::create(rawDisplay);
                if (!eglDisplay) {
                    qWarning("MojitoHwcEglBackend: GBM EglDisplay::create() failed; falling back to surfaceless EGL");
                    m_backend->clearDrmDevice();
                }
            } else {
                qWarning("MojitoHwcEglBackend: eglGetPlatformDisplayEXT(GBM) failed; falling back to surfaceless EGL");
                m_backend->clearDrmDevice();
            }
        }

        if (!eglDisplay && hasClientExtension(QByteArrayLiteral("EGL_EXT_platform_base")) && hasClientExtension(QByteArrayLiteral("EGL_MESA_platform_surfaceless"))) {
            qWarning("MojitoHwcEglBackend: falling back to EGL_PLATFORM_SURFACELESS_MESA");
            EGLDisplay rawDisplay = eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
            if (rawDisplay != EGL_NO_DISPLAY) {
                eglDisplay = KWin::EglDisplay::create(rawDisplay);
            }
        }

        if (!eglDisplay) {
            qWarning("MojitoHwcEglBackend: failed to obtain EGLDisplay");
            return false;
        }
        m_backend->setEglDisplay(std::move(eglDisplay));
    }

    auto *display = m_backend->sceneEglDisplayObject();
    if (!display) {
        return false;
    }
    setEglDisplay(display);
    return true;
}

bool MojitoHwcEglBackend::initRenderingContext()
{
    return createContext(EGL_NO_CONFIG_KHR) && makeCurrent();
}

static constexpr uint32_t kgslFormats[] = {
    DRM_FORMAT_NV12, DRM_FORMAT_P010, DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888,
    DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888, DRM_FORMAT_XRGB2101010,
    DRM_FORMAT_ARGB2101010, DRM_FORMAT_XBGR2101010, DRM_FORMAT_ABGR2101010,
    DRM_FORMAT_XBGR16161616, DRM_FORMAT_ABGR16161616,
};

static bool kgslImportLayout(const KWin::DmaBufAttributes &a)
{
    const bool ubwc = a.modifier == DRM_FORMAT_MOD_QCOM_COMPRESSED;
    const bool yuv = a.format == DRM_FORMAT_NV12 || a.format == DRM_FORMAT_P010;
    const bool wide = a.format == DRM_FORMAT_XBGR16161616 || a.format == DRM_FORMAT_ABGR16161616;
    const uint32_t bytes = a.format == DRM_FORMAT_NV12 ? 1 : (yuv ? 2 : (wide ? 8 : 4));
    if (std::find(std::begin(kgslFormats), std::end(kgslFormats), a.format) == std::end(kgslFormats)
        || (a.modifier != DRM_FORMAT_MOD_LINEAR && (!ubwc || yuv))
        || a.width <= 0 || a.width > 8192 || a.height <= 0 || a.height > 8192
        || a.planeCount != (yuv ? 2 : 1) || (yuv && ((a.width | a.height) & 1))) {
        return false;
    }
    // KWin checks protocol size and overflow. Additionally verify the
    // full storage imported by Turnip, including padded UV rows. Avoid
    // passing a regular file (even a memfd) to EGL as a DMA-BUF.
    for (int p = 0; p < a.planeCount; ++p) {
        const uint32_t pitch = a.pitch[p];
        const uint64_t rows = ((a.height >> p) + 3u) & ~3u;
        uint64_t end = a.offset[p] + rows * pitch;
        if (ubwc) {
            // Turnip FDL6 for single-level 32- or 64-bit RGB. The metadata precedes
            // the tiles. Restrict imports to the canonical pitch.
            const uint32_t width = a.width;
            const uint32_t height = a.height;
            if (a.offset[p] || pitch != ((width + 63u) & ~63u) * bytes) {
                return false;
            }
            const uint32_t blockWidth = wide ? 8 : 16;
            const uint64_t metaPitch = (((width + blockWidth - 1) / blockWidth) + 63u) & ~63u;
            const uint64_t metaRows = (((height + 3u) / 4u) + 15u) & ~15u;
            end = ((metaPitch * metaRows + 4095) & ~uint64_t(4095))
                + uint64_t((height + 15u) & ~15u) * pitch;
        }
        struct stat st {};
        if (pitch < uint32_t(a.width) * bytes || pitch > 65536
            || (pitch & 63u) || (a.offset[p] & 63u)
            || !a.fd[p].isValid() || ::fstat(a.fd[p].get(), &st)
            || st.st_size <= 0 || end > uint64_t(st.st_size)
            || st.st_size > 128 * 1024 * 1024) {
            return false;
        }
        char path[64], name[16];
        std::snprintf(path, sizeof(path), "/proc/self/fd/%d", a.fd[p].get());
        if (::readlink(path, name, sizeof(name)) < 8 || std::memcmp(name, "/dmabuf:", 8)) {
            return false;
        }
    }
    return true;
}

bool MojitoHwcEglBackend::testImportBuffer(KWin::GraphicsBuffer *buffer)
{
    if (drmDevice() && !m_backend->isVirtualDrmDevice()) {
        return AbstractEglBackend::testImportBuffer(buffer);
    }
    const auto a = buffer ? buffer->dmabufAttributes() : nullptr;
    if (!a) {
        return false;
    }
    if (m_backend->isVirtualDrmDevice()) {
        // Reject non-dmabuf fds (e.g., regular files / memfds) before touching EGL/Turnip.
        if (a->planeCount <= 0 || a->planeCount > 4 || a->width <= 0 || a->height <= 0) {
            return false;
        }
        for (int p = 0; p < a->planeCount; ++p) {
            if (!a->fd[p].isValid()) {
                return false;
            }
            char path[64], name[16];
            std::snprintf(path, sizeof(path), "/proc/self/fd/%d", a->fd[p].get());
            if (::readlink(path, name, sizeof(name)) < 8 || std::memcmp(name, "/dmabuf:", 8)) {
                return false;
            }
        }
        if (a->format == DRM_FORMAT_P010) {
            return a->planeCount == 2
                && importBufferAsImage(buffer, 0, DRM_FORMAT_R16, buffer->size()) != EGL_NO_IMAGE_KHR
                && importBufferAsImage(buffer, 1, DRM_FORMAT_GR1616, buffer->size() / 2) != EGL_NO_IMAGE_KHR;
        }
        if (a->format == DRM_FORMAT_NV12) {
            return a->planeCount == 2
                && importBufferAsImage(buffer, 0, DRM_FORMAT_R8, buffer->size()) != EGL_NO_IMAGE_KHR
                && importBufferAsImage(buffer, 1, DRM_FORMAT_GR88, buffer->size() / 2) != EGL_NO_IMAGE_KHR;
        }
        return AbstractEglBackend::testImportBuffer(buffer);
    }
    if (!m_upload || !kgslImportLayout(*a)
        || (a->modifier == DRM_FORMAT_MOD_QCOM_COMPRESSED && !m_ubwcFormats.contains(a->format))) {
        return false;
    }
    const bool p010 = a->format == DRM_FORMAT_P010;
    return a->format == DRM_FORMAT_NV12 || p010
        ? (importBufferAsImage(buffer, 0, p010 ? DRM_FORMAT_R16 : DRM_FORMAT_R8, buffer->size()) != EGL_NO_IMAGE_KHR
           && importBufferAsImage(buffer, 1, p010 ? DRM_FORMAT_GR1616 : DRM_FORMAT_GR88, buffer->size() / 2) != EGL_NO_IMAGE_KHR)
        : (importBufferAsImage(buffer) != EGL_NO_IMAGE_KHR);
}

void MojitoHwcEglBackend::init()
{
    if (!initializeEgl()) {
        setFailed("Could not initialize EGL");
        return;
    }
    if (!initRenderingContext()) {
        setFailed("Could not initialize rendering context");
        return;
    }
    const auto renderer = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
    qInfo("MojitoHwcEglBackend: GL renderer = %s", renderer ? renderer : "unknown");
    auto *display = eglDisplayObject();
    m_hardwareGpu = display && renderer && std::strstr(renderer, "zink") && std::strstr(renderer, "830")
        && epoxy_has_egl_extension(display->handle(), "EGL_EXT_image_dma_buf_import")
        && epoxy_has_egl_extension(display->handle(), "EGL_ANDROID_native_fence_sync");
    if (m_hardwareGpu && m_backend) {
        m_backend->notifyHardwareGpuReady();
    }
    if ((!m_backend->drmDevice() || m_backend->isVirtualDrmDevice())
        && renderer && std::strstr(renderer, "zink")
        && epoxy_is_desktop_gl() && epoxy_has_gl_extension("GL_ARB_buffer_storage")
        && KWin::GLTexture::supportsSwizzle()) {
        m_upload = std::make_unique<ShmUpload>(this);
    }

    if (KWin::checkGLError("MojitoHwcEglBackend::init")) {
        setFailed("GL error during MojitoHwcEglBackend init");
        return;
    }

    setSupportsBufferAge(false);
    // Enable zwp_linux_dmabuf_v1 v4 by default when the isolated virtual DRM
    // render node (/dev/dri/renderD129) is present, unless explicitly disabled.
    // A test compositor in its own mount namespace may override via MOJITO_WL_DMABUF.
    struct stat renderDev {};
    const bool hasVirtualDrm = !::stat("/dev/dri/renderD129", &renderDev) && S_ISCHR(renderDev.st_mode);
    const bool allowDmaBuf = qEnvironmentVariableIsSet("MOJITO_WL_DMABUF")
        ? qEnvironmentVariableIntValue("MOJITO_WL_DMABUF") == 1
        : (::access("/etc/mojito-kwin-no-dmabuf", F_OK) != 0
           && (hasVirtualDrm || ::access("/etc/mojito-kwin-dmabuf", F_OK) == 0));
    // AbstractEglBackend::initWayland() unconditionally calls waylandServer()->setRenderBackend(this),
    // which dereferences backend->drmDevice()->supportsSyncObjTimelines() in KWin 6.3.6.
    // On Layer 3 /dev/dri/renderD129 (mojito_drm), this enables both zwp_linux_dmabuf_v1 v4
    // (main_device=226:129) and wp_linux_drm_syncobj_v1 explicit sync.
    if (m_backend->drmDevice()) {
        installNativeFenceHook();
        if (!m_backend->isVirtualDrmDevice() || allowDmaBuf) {
            initWayland();
            if (m_backend->isVirtualDrmDevice() && !m_tranches.isEmpty()
                && KWin::waylandServer() && KWin::waylandServer()->linuxDmabuf()) {
                bool updated = false;
                auto &table = m_tranches.first().formatTable;
                for (const uint32_t yuvFmt : {DRM_FORMAT_NV12, DRM_FORMAT_P010}) {
                    auto &mods = table[yuvFmt];
                    if (!mods.contains(DRM_FORMAT_MOD_LINEAR)) {
                        mods.append(DRM_FORMAT_MOD_LINEAR);
                        updated = true;
                    }
                }
                for (auto it = table.constBegin(); it != table.constEnd(); ++it) {
                    if (it.value().contains(DRM_FORMAT_MOD_QCOM_COMPRESSED)
                        && !m_ubwcFormats.contains(it.key())) {
                        m_ubwcFormats.append(it.key());
                    }
                }
                if (updated) {
                    KWin::waylandServer()->linuxDmabuf()->setSupportedFormatsWithModifiers(m_tranches);
                }
                qInfo("MojitoHwcEglBackend: Layer 3 renderD129 Wayland DRM active (dmabuf v4 + syncobj), %lld formats with UBWC",
                      static_cast<long long>(m_ubwcFormats.size()));
            }
        } else {
            qInfo("MojitoHwcEglBackend: renderD129 DMA-BUF disabled by override; skipping initWayland");
        }
    } else if (allowDmaBuf && m_upload && KWin::waylandServer()
               && eglDisplayObject()->hasExtension(QByteArrayLiteral("EGL_EXT_image_dma_buf_import"))) {
        // Legacy KGSL-only import path (when renderD129 DrmDevice is unavailable).
        struct stat device {};
        const bool haveDev = hasVirtualDrm
            ? (device = renderDev, true)
            : (!::stat("/dev/kgsl-3d0", &device) && S_ISCHR(device.st_mode));
        if (haveDev) {
            KWin::LinuxDmaBufV1Feedback::Tranche tranche{device.st_rdev, {}, {}};
            const auto supported = eglDisplayObject()->nonExternalOnlySupportedDrmFormats();
            for (uint32_t format : kgslFormats) {
                if (format != DRM_FORMAT_NV12 && format != DRM_FORMAT_P010
                    && !supported.value(format).contains(DRM_FORMAT_MOD_LINEAR)) {
                    continue;
                }
                QList<uint64_t> modifiers{DRM_FORMAT_MOD_LINEAR};
                if (format != DRM_FORMAT_NV12 && format != DRM_FORMAT_P010
                    && supported.value(format).contains(DRM_FORMAT_MOD_QCOM_COMPRESSED)) {
                    modifiers.prepend(DRM_FORMAT_MOD_QCOM_COMPRESSED);
                    m_ubwcFormats.append(format);
                }
                tranche.formatTable.insert(format, modifiers);
            }
            auto *dmabuf = KWin::waylandServer()->linuxDmabuf();
            dmabuf->setSupportedFormatsWithModifiers({tranche});
            dmabuf->setRenderBackend(this);
            qInfo("MojitoHwcEglBackend: %s DMA-BUF imports enabled (dev=%u:%u), %lld RGB formats with UBWC",
                  hasVirtualDrm ? "renderD129" : "KGSL",
                  major(device.st_rdev), minor(device.st_rdev),
                  static_cast<long long>(m_ubwcFormats.size()));
        }
    } else {
        qInfo("MojitoHwcEglBackend: no DRM device (CPU-SHM / software mode); skipping initWayland (wl_drm/linux-dmabuf/syncobj)");
    }

    // Only strip QCOM_COMPRESSED from BGRA/BGRX when Android msm_drm direct multi-plane scanout
    // is used (QTI Gralloc4/SDM lacks BGRA UBWC). On Layer 3 renderD129, KWin samples client
    // buffers directly in Adreno 830 Turnip/Zink where BGRA/BGRX UBWC works natively.
    if (m_backend->drmDevice() && !m_backend->isVirtualDrmDevice()
        && !m_tranches.isEmpty() && KWin::waylandServer() && KWin::waylandServer()->linuxDmabuf()) {
        for (auto &tranche : m_tranches) {
            for (const uint32_t bgraFmt : {DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888}) {
                if (auto it = tranche.formatTable.find(bgraFmt); it != tranche.formatTable.end()) {
                    it->removeAll(DRM_FORMAT_MOD_QCOM_COMPRESSED);
                    if (!it->contains(DRM_FORMAT_MOD_LINEAR)) {
                        it->append(DRM_FORMAT_MOD_LINEAR);
                    }
                }
            }
        }
        KWin::waylandServer()->linuxDmabuf()->setSupportedFormatsWithModifiers(m_tranches);
    }

    const auto existingOutputs = m_backend->outputs();
    for (KWin::Output *output : existingOutputs) {
        addOutput(output);
    }

    connect(m_backend, &MojitoHwcBackend::outputAdded, this, &MojitoHwcEglBackend::addOutput);
    connect(m_backend, &MojitoHwcBackend::outputRemoved, this, &MojitoHwcEglBackend::removeOutput);
}

void MojitoHwcEglBackend::addOutput(KWin::Output *output)
{
    makeCurrent();
    OutputLayers layers;
    layers.primary = std::make_unique<MojitoHwcEglLayer>(output, this);
    layers.cursor = std::make_unique<MojitoHwcCursorLayer>(output, this);
    m_outputs[output] = std::move(layers);
}

void MojitoHwcEglBackend::removeOutput(KWin::Output *output)
{
    makeCurrent();
    // Drain any in-flight GPU work and retire deferred wl_shm pins before
    // tearing down swapchain textures/FBOs belonging to this output.
    glFinish();
    if (m_upload) {
        m_upload->retireDeferred(KWin::FileDescriptor{}, /*alreadySynced=*/true);
    }
    m_outputs.erase(output);
}

std::unique_ptr<KWin::SurfaceTexture> MojitoHwcEglBackend::createSurfaceTextureWayland(KWin::SurfacePixmap *pixmap)
{
    if (m_upload) {
        return std::make_unique<ShmSurfaceTexture>(this, pixmap, *m_upload);
    }
    return std::make_unique<KWin::BasicEGLSurfaceTextureWayland>(this, pixmap);
}

KWin::OutputLayer *MojitoHwcEglBackend::primaryLayer(KWin::Output *output)
{
    auto it = m_outputs.find(output);
    return it != m_outputs.end() ? it->second.primary.get() : nullptr;
}

KWin::OutputLayer *MojitoHwcEglBackend::cursorLayer(KWin::Output *output)
{
    auto it = m_outputs.find(output);
    return it != m_outputs.end() ? it->second.cursor.get() : nullptr;
}

std::pair<std::shared_ptr<KWin::GLTexture>, KWin::ColorDescription> MojitoHwcEglBackend::textureForOutput(KWin::Output *output) const
{
    auto it = m_outputs.find(output);
    if (it == m_outputs.end() || !it->second.primary) {
        return {nullptr, KWin::ColorDescription::sRGB};
    }
    return {it->second.primary->texture(), KWin::ColorDescription::sRGB};
}

bool MojitoHwcEglBackend::present(KWin::Output *output, const std::shared_ptr<KWin::OutputFrame> &frame)
{
    bool submitted = false;
    uint64_t slotSkips = 0;
    auto it = m_outputs.find(output);
    if (it != m_outputs.end() && it->second.primary) {
        MojitoHwcEglLayer *layer = it->second.primary.get();
        ShwcPresentLayers multiPlane{};
        uint32_t directBufId = 0;
        QRect damageRect;
        if (layer->consumePendingMultiPlanePresent(multiPlane)) {
            submitted = m_backend->sendPresentLayers(multiPlane);
            if (!submitted) {
                layer->rollbackPendingMultiPlane(multiPlane);
            }
        } else if (layer->consumePendingDirectPresent(directBufId, damageRect)) {
            submitted = m_backend->sendPresentDirectBuf(directBufId, damageRect);
            if (!submitted) {
                layer->releaseDirectBuf(directBufId, KWin::FileDescriptor{});
                return false;
            }
        } else {
            uint32_t slotIndex = 0;
            KWin::FileDescriptor renderFence;
            QRegion damage;
            if (layer->consumePendingPresent(slotIndex, damage, renderFence)) {
                auto *hwc = static_cast<MojitoHwcOutput *>(output);
                if (Q_UNLIKELY(hwc->traceWakeFences())) {
                    hwc->rememberWakeFence(renderFence);
                }
                submitted = m_backend->sendPresentFrame(slotIndex, damage, std::move(renderFence));
                if (!submitted) {
                    layer->rollbackPendingPresent(slotIndex);
                }
            }
        }
        slotSkips = layer->takeSlotBusySkipCount();
    }

    static_cast<MojitoHwcOutput *>(output)->present(frame, submitted, slotSkips);
    return true;
}

bool MojitoHwcEglBackend::importSwapchain(KWin::Output *output, const ShwcSwapchainInit &init, const int slotFds[kMaxSwapchainSlots])
{
    auto it = m_outputs.find(output);
    if (it == m_outputs.end() || !it->second.primary) {
        return false;
    }
    return it->second.primary->importSwapchain(init, slotFds);
}

void MojitoHwcEglBackend::resetSwapchain(KWin::Output *output)
{
    auto it = m_outputs.find(output);
    if (it != m_outputs.end()) {
        if (it->second.primary) {
            it->second.primary->resetSwapchain();
        }
        if (it->second.cursor) {
            it->second.cursor->resetCursorSwapchain();
        }
    }
}

void MojitoHwcEglBackend::releaseSlot(KWin::Output *output, uint32_t slotIndex, KWin::FileDescriptor &&releaseFenceFd)
{
    auto it = m_outputs.find(output);
    if (it != m_outputs.end() && it->second.primary) {
        it->second.primary->releaseSlot(slotIndex, std::move(releaseFenceFd));
    }
}

void MojitoHwcEglBackend::onDirectBufAck(KWin::Output *output, uint32_t bufId, bool accepted)
{
    auto it = m_outputs.find(output);
    if (it != m_outputs.end() && it->second.primary) {
        it->second.primary->onDirectBufAck(bufId, accepted);
    }
}

void MojitoHwcEglBackend::releaseDirectBuf(KWin::Output *output, uint32_t bufId, KWin::FileDescriptor &&releaseFenceFd)
{
    auto it = m_outputs.find(output);
    if (it != m_outputs.end() && it->second.primary) {
        it->second.primary->releaseDirectBuf(bufId, std::move(releaseFenceFd));
    }
}

void MojitoHwcEglBackend::scheduleFullRepaint(KWin::Output *output)
{
    auto it = m_outputs.find(output);
    if (it != m_outputs.end() && it->second.primary) {
        it->second.primary->scheduleFullRepaint();
    }
}

void MojitoHwcEglBackend::onOutputGeometryChanged(KWin::Output *output)
{
    auto it = m_outputs.find(output);
    if (it != m_outputs.end() && it->second.cursor) {
        it->second.cursor->invalidateForGeometryChange();
    }
}

bool MojitoHwcEglBackend::importCursorSwapchain(KWin::Output *output, const ShwcCursorInit &init, const int slotFds[kMaxCursorSlots])
{
    auto it = m_outputs.find(output);
    if (it == m_outputs.end() || !it->second.cursor) {
        return false;
    }
    return it->second.cursor->importCursorSwapchain(init, slotFds);
}

void MojitoHwcEglBackend::releaseCursorSlot(KWin::Output *output, uint32_t slotIndex, KWin::FileDescriptor &&releaseFenceFd)
{
    auto it = m_outputs.find(output);
    if (it != m_outputs.end() && it->second.cursor) {
        it->second.cursor->releaseCursorSlot(slotIndex, std::move(releaseFenceFd));
    }
}

bool MojitoHwcEglBackend::updateCursorLayer(KWin::Output *output)
{
    auto it = m_outputs.find(output);
    if (it == m_outputs.end() || !it->second.cursor) {
        return false;
    }
    return it->second.cursor->updateCursor();
}

} // namespace mojito_hwc
