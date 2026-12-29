// SPDX-License-Identifier: GPL-2.0-or-later
// Disposable telemetry builds only, never part of the installed desktop.
#pragma once

#include "mojito_hwc_protocol.h"
#include "mojito_render_signal.h"
#include "opengl/egldisplay.h"
#include "opengl/eglnativefence.h"
#include "opengl/gltexture.h"

#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <QSocketNotifier>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <deque>
#include <memory>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mojito_hwc
{

// Sample the actual output texture after handing its render fence to the
// viewer. The read-only dispatch runs on the same GL queue as rendering,
// before reuse. Its own completion fence must never count as a present.
class MotionProbe final : public QObject
{
    static constexpr unsigned kRows = 64;
    static constexpr unsigned kCols = 32;
    static constexpr unsigned kLanes = 4;
    using Samples = std::array<uint32_t, kCols * kRows * kLanes>;
    struct Readback {
        GLuint name = 0;
        const uint32_t *data = nullptr;
    };
    struct Pending {
        uint64_t submitted;
        int fence;
        int complete;
        unsigned index;
        unsigned slot;
        QSocketNotifier *notifier;
    };
    std::array<Readback, 8> buffers{};
    std::deque<Pending> queue;
    unsigned cursor = 0;
    EGLContext context = EGL_NO_CONTEXT;
    GLuint shaderProgram = 0, sampler = 0;
    std::array<Samples, kMaxSwapchainSlots + 1> history{};
    std::array<uint64_t, kMaxSwapchainSlots + 1> identifiers{};
    uint64_t serial = 0;
    bool valid = false;
    bool armed = false;

    static uint64_t now()
    {
        using namespace std::chrono;
        return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
    }

    static constexpr unsigned sampleX(unsigned i, unsigned j, unsigned lane)
    {
        return (1616 + 19*i + ((j/2)*7 + (j%2)*11)%19) ^ (lane*4);
    }

    static constexpr unsigned sampleY(unsigned j) { return 1016 + (17*j)/2; }

    bool allocate()
    {
        if (!epoxy_is_desktop_gl() || epoxy_gl_version() < 44) return false;
        constexpr const char *source = R"glsl(#version 430 core
layout(local_size_x=128) in;
layout(binding=0) uniform sampler2D plane;
layout(std430,binding=0) writeonly buffer Results { uint values[]; };
void main() {
    uint index = gl_GlobalInvocationID.x;
    int lane = int(index & 3u);
    int i = int((index >> 2u) & 31u);
    int j = int(index >> 7u);
    int x = (1616 + 19*i + ((j/2)*7 + (j%2)*11)%19) ^ (lane*4);
    int y = 1016 + (17*j)/2;
    values[index] = packUnorm4x8(texelFetch(plane, ivec2(x, y), 0)) & 0x00ffffffu;
})glsl";
        GLuint cs = glCreateShader(GL_COMPUTE_SHADER);
        glShaderSource(cs, 1, &source, nullptr);
        glCompileShader(cs);
        shaderProgram = glCreateProgram();
        glAttachShader(shaderProgram, cs);
        glLinkProgram(shaderProgram);
        glDeleteShader(cs);
        GLint success = 0;
        glGetProgramiv(shaderProgram, GL_LINK_STATUS, &success);
        if (!success) return false;
        glGenSamplers(1, &sampler);
        glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        GLint previous = 0;
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
        for (auto &b : buffers) {
            constexpr auto flags = GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
            glGenBuffers(1, &b.name);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, b.name);
            glBufferStorage(GL_SHADER_STORAGE_BUFFER, sizeof(Samples), nullptr, flags);
            b.data = static_cast<const uint32_t *>(
                glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, sizeof(Samples), flags));
            if (!b.data) break;
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, previous);
        if (!buffers.back().data || glGetError() != GL_NO_ERROR) return false;
        context = eglGetCurrentContext();
        std::fprintf(stderr, "MojitoGrid GL %d, 8192 samples\n", epoxy_gl_version());
        return context != EGL_NO_CONTEXT;
    }

    bool readTexture(GLuint texture)
    {
        GLint program = 0, active = 0, tex = 0, filter = 0, ssbo = 0, block = 0;
        GLint64 offset = 0, size = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
        glGetIntegerv(GL_SAMPLER_BINDING, &filter);
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &ssbo);
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 0, &block);
        if (block) {
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, 0, &offset);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, 0, &size);
        }
        glUseProgram(shaderProgram);
        glBindSampler(0, sampler);
        glBindTexture(GL_TEXTURE_2D, texture);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buffers[cursor].name);
        glDispatchCompute(kRows, 1, 1);
        glMemoryBarrier(GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT);
        if (size > 0) glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, block, offset, size);
        else glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, block);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
        glBindTexture(GL_TEXTURE_2D, tex);
        glBindSampler(0, filter);
        glUseProgram(program);
        glActiveTexture(active);
        return glGetError() == GL_NO_ERROR;
    }

    void pop()
    {
        auto &p = queue.front();
        p.notifier->setEnabled(false);
        p.notifier->deleteLater();
        close(p.complete);
        close(p.fence);
        queue.pop_front();
    }

    void reset()
    {
        while (!queue.empty()) pop();
        valid = armed = false;
        serial = 0;
    }

    void drain()
    {
        while (!queue.empty()) {
            const auto &p = queue.front();
            pollfd pollFd{p.complete, POLLIN, 0};
            int rc;
            do {
                rc = poll(&pollFd, 1, 0);
            } while (rc < 0 && errno == EINTR);
            if (rc == 0) return;
            const auto start = now();
            const auto ready = renderSignalNs(p.fence, start);
            const auto &b = buffers[p.index];
            int changed = 0;
            unsigned span = 0, sparse = 0;
            uint64_t identity = 0;
            if (rc < 0 || pollFd.revents != POLLIN || !ready || !b.data) {
                changed = -2;
            } else {
                Samples current;
                const auto &previous = history[serial % history.size()];
                // Distinguish a slow subpixel tail spread over the interior
                // from a local caret or pointer change. No pixels leave here.
                unsigned x0 = 3840, x1 = 0, y0 = 2560, y1 = 0;
                unsigned sample = 0;
                for (unsigned j = 0; j < kRows; ++j) {
                    for (unsigned i = 0; i < kCols; ++i) {
                        for (unsigned lane = 0; lane < kLanes; ++lane, ++sample) {
                            const auto x = sampleX(i, j, lane);
                            const auto value = b.data[sample] & 0x00ffffff;
                            current[sample] = value;
                            if (previous[sample] == value) continue;
                            ++changed;
                            sparse += (j%2 == 0 && lane == 0);
                            x0 = std::min(x0, x);
                            x1 = std::max(x1, x);
                            y0 = std::min(y0, sampleY(j));
                            y1 = std::max(y1, sampleY(j));
                        }
                    }
                }
                if (!compareLinear(p.slot, current)) error(9);
                if (!valid) {
                    changed = -1;
                    sparse = 0;
                } else if (changed) {
                    span = std::max(x1-x0, y1-y0);
                }
                for (size_t i = 0; valid && i < history.size() && i < serial; ++i) {
                    size_t index = (serial-i) % history.size();
                    if (current == history[index]) {
                        identity = identifiers[index];
                        break;
                    }
                }
                size_t index = ++serial % history.size();
                if (!identity) identity = serial;
                history[index] = current;
                identifiers[index] = identity;
            }
            valid = changed != -2;
            std::fprintf(stderr, "MojitoMotion %llu %llu %d %llu %llu %u %u\n",
                         static_cast<unsigned long long>(p.submitted),
                         static_cast<unsigned long long>(ready), changed,
                         static_cast<unsigned long long>(now() - start),
                         static_cast<unsigned long long>(identity), span, sparse);
            pop();
        }
    }

    std::array<const uint32_t *, kMaxSwapchainSlots> linear{};
    static constexpr size_t kPlaneBytes = 3840ULL * 2560 * 4;
    bool comparing = false;

    bool compareLinear(unsigned slot, const Samples &current)
    {
        if (!comparing) return true;
        const auto *pixels = linear[slot];
        if (!pixels) return false;
        asm volatile("dsb sy" ::: "memory");
        for (unsigned j = 0; j < kRows; ++j) {
            for (unsigned i = 0; i < kCols; ++i) {
                const auto *line = pixels + 3840 * sampleY(j) + sampleX(i, j, 0);
                asm volatile("dc civac, %0" :: "r"(line) : "memory");
            }
        }
        asm volatile("dsb sy" ::: "memory");
        unsigned n = 0;
        for (unsigned j = 0; j < kRows; ++j) {
            for (unsigned i = 0; i < kCols; ++i) {
                for (unsigned k = 0; k < kLanes; ++k, ++n) {
                    if (current[n] != (pixels[3840*sampleY(j)+sampleX(i,j,k)] & 0xffffff)) return false;
                }
            }
        }
        return true;
    }

    static void error(unsigned reason)
    {
        // Reject the entire capture, never substitute a guessed time or pixel.
        std::fprintf(stderr, "MojitoMotion 0 0 -2 %u\n", reason);
    }

public:
    void detach()
    {
        reset();
        for (auto &pixels : linear) {
            if (pixels) munmap(const_cast<uint32_t *>(pixels), kPlaneBytes);
            pixels = nullptr;
        }
        comparing = false;
    }

    void attach(const ShwcSwapchainInit &init, const int *fds)
    {
        detach();
        comparing = access("/opt/mojito-build/motion28/grid-check", F_OK) == 0;
        if (!comparing) return;
        if (init.width != 3840 || init.height != 2560 || !init.slot_count ||
            init.slot_count > linear.size()) return error(10);
        for (uint32_t i = 0; i < init.slot_count; ++i) {
            const auto &d = init.slot_descs[i];
            struct stat st{};
            if (d.drm_modifier != kDrmModGpuCopy || d.stride_bytes != 15360 ||
                d.offset_bytes || fstat(fds[i], &st) || st.st_size < off_t(kPlaneBytes)) return error(11);
            void *p = mmap(nullptr, kPlaneBytes, PROT_READ, MAP_SHARED, fds[i], 0);
            if (p == MAP_FAILED) return error(12);
            linear[i] = static_cast<const uint32_t *>(p);
        }
        std::fprintf(stderr, "MojitoGrid checking each sample against linear storage\n");
    }

    struct Observation {
        uint64_t time;
        int fence;
    };

    Observation begin(int render)
    {
        if (access("/opt/mojito-build/motion28/armed", F_OK) != 0) {
            if (armed) reset();
            return {};
        }
        armed = true;
        const auto stamp = now();
        return {stamp, render < 0 ? -1 : fcntl(render, F_DUPFD_CLOEXEC, 0)};
    }

    void end(Observation o, unsigned slot, bool submitted, const std::shared_ptr<KWin::GLTexture> &tex,
             KWin::EglDisplay *display)
    {
        if (!o.time) return;
        KWin::FileDescriptor render(o.fence);
        if (!submitted || !render.isValid() || slot >= kMaxSwapchainSlots || !display ||
            !tex || !tex->texture() || tex->size() != QSize(3840, 2560)) return error(1);
        if (eglGetCurrentContext() == EGL_NO_CONTEXT) return error(2);
        if (!shaderProgram && !allocate()) return error(3);
        if (context != eglGetCurrentContext()) return error(4);
        drain();
        if (queue.size() == buffers.size() || !readTexture(tex->texture())) return error(5);
        KWin::EGLNativeFence fence(display);
        if (!fence.isValid()) return error(6);
        auto fd = fence.takeFileDescriptor();
        if (!fd.isValid()) return error(7);
        auto *notifier = new QSocketNotifier(fd.get(), QSocketNotifier::Read, this);
        queue.push_back({o.time, render.take(), fd.take(), cursor, slot, notifier});
        cursor = (cursor+1) % buffers.size();
        connect(notifier, &QSocketNotifier::activated, this, [this, notifier]() {
            notifier->setEnabled(false);
            drain();
        });
    }

    void release(unsigned slot)
    {
        if (!comparing || queue.empty()) return;
        drain();
        for (const auto &p : queue) {
            if (p.slot == slot) {
                error(8);
                reset();
                break;
            }
        }
    }

    ~MotionProbe() override { detach(); }
};

inline MotionProbe &motionProbe()
{
    static MotionProbe probe;
    return probe;
}

} // namespace mojito_hwc
