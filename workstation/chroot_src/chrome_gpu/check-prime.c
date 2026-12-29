// SPDX-License-Identifier: Apache-2.0
// VA DMA-BUF interop across two independent clients, without opening DRM.
#define _GNU_SOURCE
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define VA(call) do { VAStatus st = (call); if (st != VA_STATUS_SUCCESS) { \
    fprintf(stderr, "line %d: %s: %s\n", __LINE__, #call, vaErrorStr(st)); exit(1); } } while (0)

enum { WIDTH = 854, HEIGHT = 480, PRIME = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME,
       PRIME2 = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 };
typedef VADRMPRIMESurfaceDescriptor Frame;

static VADisplay start(void) {
    int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    REQUIRE(fd >= 0 && !vaGetDisplayDRM(fd) && !vaGetDisplayDRM(-2));
    REQUIRE(close(fd) == 0);
    VADisplay d = vaGetDisplayDRM(-1);
    REQUIRE(d);
    int major, minor;
    VA(vaInitialize(d, &major, &minor));
    return d;
}

static void pattern(VADisplay d, VASurfaceID surface, int ten, int write_pixels) {
    VAImage img;
    VA(vaDeriveImage(d, surface, &img));
    REQUIRE(img.format.fourcc == (ten ? VA_FOURCC_P010 : VA_FOURCC_NV12));
    REQUIRE(img.num_planes == 2 && img.width >= WIDTH && img.height >= HEIGHT);
    void *data;
    VA(vaMapBuffer(d, img.buf, &data));
    for (int p = 0; p < 2; p++) {
        for (int y = 0; y < HEIGHT / (p + 1); y++) {
            uint8_t *row = (uint8_t *)data + img.offsets[p] + y * img.pitches[p];
            for (int x = 0; x < WIDTH; x++) {
                unsigned int sample = x + y * 13 + p * 67;
                if (ten) {
                    uint16_t val = (sample & 1023) << 6;
                    if (write_pixels) ((uint16_t *)row)[x] = val;
                    else REQUIRE(((uint16_t *)row)[x] == val);
                } else if (write_pixels) row[x] = sample;
                else REQUIRE(row[x] == (sample & 255));
            }
        }
    }
    VA(vaUnmapBuffer(d, img.buf));
    VA(vaDestroyImage(d, img.image_id));
    VA(vaSyncSurface2(d, surface, 0));
}

static void transfer(int socket, Frame *frame, int send_frame) {
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct iovec part = {frame, sizeof(*frame)};
    struct msghdr msg = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = control.data,
                         .msg_controllen = sizeof(control.data)};
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    if (send_frame) {
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &frame->objects[0].fd, sizeof(int));
        REQUIRE(sendmsg(socket, &msg, MSG_NOSIGNAL) == sizeof(*frame));
    } else {
        REQUIRE(recvmsg(socket, &msg, MSG_CMSG_CLOEXEC) == sizeof(*frame));
        REQUIRE(!(msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC)));
        REQUIRE(cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS &&
                cm->cmsg_len == CMSG_LEN(sizeof(int)));
        memcpy(&frame->objects[0].fd, CMSG_DATA(cm), sizeof(int));
    }
}

static void produce(int socket) {
    VADisplay d = start();
    for (int ten = 0; ten < 2; ten++) {
        for (int separate = 0; separate < 2; separate++) {
            unsigned rt = ten ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
            VASurfaceID surface;
            VA(vaCreateSurfaces(d, rt, WIDTH, HEIGHT, &surface, 1, NULL, 0));
            pattern(d, surface, ten, 1);
            Frame frame;
            unsigned layers = separate ? VA_EXPORT_SURFACE_SEPARATE_LAYERS :
                                         VA_EXPORT_SURFACE_COMPOSED_LAYERS;
            VA(vaExportSurfaceHandle(d, surface, PRIME2, VA_EXPORT_SURFACE_READ_ONLY | layers, &frame));
            REQUIRE(frame.num_objects == 1 && frame.num_layers == (unsigned)(separate + 1));
            REQUIRE(fcntl(frame.objects[0].fd, F_GETFD) == FD_CLOEXEC);
            VA(vaDestroySurfaces(d, &surface, 1));
            transfer(socket, &frame, 1);
            close(frame.objects[0].fd);
        }
    }
    VA(vaTerminate(d));
}

static void consume(int socket) {
    VADisplay d = start();
    for (int ten = 0; ten < 2; ten++) {
        for (int separate = 0; separate < 2; separate++) {
            Frame frame;
            transfer(socket, &frame, 0);
            int fd = frame.objects[0].fd;
            struct stat src, dst;
            REQUIRE(fstat(fd, &src) == 0);
            uintptr_t handle = fd;
            unsigned rt = ten ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
            VASurfaceAttribExternalBuffers legacy = {
                .pixel_format = frame.fourcc, .width = WIDTH, .height = HEIGHT,
                .data_size = frame.objects[0].size, .num_planes = 2,
                .pitches = {frame.layers[0].pitch[0],frame.layers[separate].pitch[!separate]},
                .offsets = {0, frame.layers[separate].offset[!separate]},
                .buffers = &handle, .num_buffers = 1
            };
            VASurfaceAttrib attrs[] = {
                {VASurfaceAttribMemoryType, VA_SURFACE_ATTRIB_SETTABLE,
                 {.type = VAGenericValueTypeInteger, .value.i = PRIME2}},
                {VASurfaceAttribExternalBufferDescriptor, VA_SURFACE_ATTRIB_SETTABLE,
                 {.type = VAGenericValueTypePointer, .value.p = &frame}}
            };
            VASurfaceID surfaces[2];
            frame.objects[0].size = 8;
            REQUIRE(vaCreateSurfaces(d, rt, WIDTH, HEIGHT, surfaces, 1, attrs, 2) != VA_STATUS_SUCCESS);
            frame.objects[0].size = legacy.data_size;
            frame.objects[0].drm_format_modifier = UINT64_MAX;
            REQUIRE(vaCreateSurfaces(d, rt, WIDTH, HEIGHT, surfaces, 1, attrs, 2) != VA_STATUS_SUCCESS);
            frame.objects[0].drm_format_modifier = 0;
            VA(vaCreateSurfaces(d, rt, WIDTH, HEIGHT, surfaces, 1, attrs, 2));
            attrs[0].value.value.i = PRIME;
            attrs[1].value.value.p = &legacy;
            VA(vaCreateSurfaces(d, rt, WIDTH, HEIGHT, surfaces + 1, 1, attrs, 2));
            REQUIRE(close(fd) == 0);
            for (int n = 0; n < 2; n++) {
                pattern(d, surfaces[n], ten, 0);
                Frame out;
                VA(vaExportSurfaceHandle(d, surfaces[n], PRIME2, VA_EXPORT_SURFACE_READ_ONLY, &out));
                REQUIRE(fstat(out.objects[0].fd, &dst) == 0);
                REQUIRE(src.st_dev == dst.st_dev && src.st_ino == dst.st_ino);
                close(out.objects[0].fd);
            }
            VA(vaDestroySurfaces(d, surfaces, 2));
        }
    }
    VA(vaTerminate(d));
}

int main(void) {
    int pair[2], status;
    REQUIRE(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0);
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (!pid) {
        close(pair[0]);
        consume(pair[1]);
        close(pair[1]);
        _exit(0);
    }
    close(pair[1]);
    produce(pair[0]);
    close(pair[0]);
    REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    puts("VA PRIME/PRIME_2 separate + composed NV12/P010 IPC, pixels and inode PASS");
    return 0;
}
