// SPDX-License-Identifier: Apache-2.0
#define CL_TARGET_OPENCL_VERSION 300
#define CL_USE_DEPRECATED_OPENCL_1_2_APIS
#include <CL/cl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define CHECK(command) do { cl_int err_ = (command); if (err_) { \
    fprintf(stderr, "%s failed (%d)\n", #command, err_); return 1; } } while (0)

static int has_kgsl(void) {
    struct stat node, fd;
    if (stat("/dev/kgsl-3d0", &node)) return 0;
    for (int i = 0; i < 4096; ++i)
        if (!fstat(i, &fd) && S_ISCHR(fd.st_mode) && node.st_rdev == fd.st_rdev)
            return 1;
    return 0;
}

int main(void) {
    cl_platform_id platform;
    cl_device_id dev;
    cl_int rc;
    char name[256];
    CHECK(clGetPlatformIDs(1, &platform, NULL));
    CHECK(clGetDeviceIDs(platform, CL_DEVICE_TYPE_GPU, 1, &dev, NULL));
    CHECK(clGetDeviceInfo(dev, CL_DEVICE_NAME, sizeof name, name, NULL));
    puts(name);
    if (!strstr(name, "Adreno") || !strstr(name, "830")) return 1;
    char vendor[128], cts[128];
    cl_uint units, mhz, vendor_id;
    CHECK(clGetDeviceInfo(dev, CL_DEVICE_VENDOR, sizeof vendor, vendor, NULL));
    CHECK(clGetDeviceInfo(dev, CL_DEVICE_VENDOR_ID, sizeof vendor_id, &vendor_id, NULL));
    CHECK(clGetDeviceInfo(dev, CL_DEVICE_MAX_COMPUTE_UNITS, sizeof units, &units, NULL));
    CHECK(clGetDeviceInfo(dev, CL_DEVICE_MAX_CLOCK_FREQUENCY, sizeof mhz, &mhz, NULL));
    CHECK(clGetDeviceInfo(dev, CL_DEVICE_LATEST_CONFORMANCE_VERSION_PASSED, sizeof cts, cts, NULL));
    printf("Vendor %s (0x%x), %u compute units, %u MHz peak, CTS %s\n",
           vendor, vendor_id, units, mhz, cts);
    if (strcmp(vendor, "QUALCOMM") || vendor_id != 0x5143 || units != 12 || mhz != 1100 ||
        strcmp(cts, "v0000-01-01-00")) return 1;
    char profile[128];
    cl_uint reads, writes, samplers;
    CHECK(clGetDeviceInfo(dev, CL_DEVICE_PROFILE, sizeof profile, profile, NULL));
    CHECK(clGetDeviceInfo(dev, CL_DEVICE_MAX_READ_IMAGE_ARGS, sizeof reads, &reads, NULL));
    CHECK(clGetDeviceInfo(dev, CL_DEVICE_MAX_WRITE_IMAGE_ARGS, sizeof writes, &writes, NULL));
    CHECK(clGetDeviceInfo(dev, CL_DEVICE_MAX_SAMPLERS, sizeof samplers, &samplers, NULL));
    printf("%s, %u read images, %u write images, %u samplers\n", profile, reads, writes, samplers);
    if (strcmp(profile, "FULL_PROFILE") || reads < 128 || writes < 64 || samplers < 32) return 1;
    cl_context ctx = clCreateContext(NULL, 1, &dev, NULL, NULL, &rc);
    CHECK(rc);
    cl_command_queue queue = clCreateCommandQueue(ctx, dev, CL_QUEUE_PROFILING_ENABLE, &rc);
    CHECK(rc);
    const char *src =
        "__kernel void check(__global uint *a, read_only image2d_t b, write_only image2d_t c) {"
        " int2 pos = (int2)(get_global_id(0)-get_global_offset(0),"
        "                   get_global_id(1)-get_global_offset(1));"
        " if (pos.x >= 1025 || pos.y >= 513) return;"
        " if (get_global_offset(0)!=17 || get_global_offset(1)!=23 ||"
        "     get_global_size(0)!=1025 || get_global_size(1)!=513 ||"
        "     get_num_groups(0)!=1025 || get_num_groups(1)!=513 ||"
        "     get_group_id(0)!=pos.x || get_group_id(1)!=pos.y) return;"
        " uint i = pos.y * get_global_size(0) + pos.x;"
        " uint x = a[i], divisor = i % 31u + 1u;"
        // Merge ordinary and explicitly rounded integer overloads. Keep
        // saturating conversions and directed floating-point rounding.
        " uint3 v = (uint3)(x, x>>8, x>>16);"
        " uchar3 plain = convert_uchar3(v), rounded = convert_uchar3_rte(v);"
        " uint bytes = (uint)plain.x | ((uint)rounded.y<<8) | ((uint)rounded.z<<16);"
        " int s = (int)((x>>22) & 1023u) - 256;"
        " uint clamped = convert_uchar_sat_rtn(s);"
        " uint limit = (uint)convert_int_sat_rtz(x);"
        " uint up = convert_uint_rtp((float)(x & 65535u) + 0.25f);"
        " a[i] = (x/divisor) ^ as_uint(as_int(x)/(int)divisor) ^ (x%divisor) ^ i"
        "        ^ bytes ^ (clamped << 24) ^ limit ^ up;"
        " write_imageui(c, pos, read_imageui(b, pos).wzyx); }";
    cl_program pr = clCreateProgramWithSource(ctx, 1, &src, NULL, &rc);
    CHECK(rc);
    rc = clBuildProgram(pr, 1, &dev, "-cl-std=CL1.2", NULL, NULL);
    if (rc) {
        char log[8192] = {0};
        clGetProgramBuildInfo(pr, dev, CL_PROGRAM_BUILD_LOG, sizeof log, log, NULL);
        fprintf(stderr, "%s\n", log);
        CHECK(rc);
    }
    cl_kernel k = clCreateKernel(pr, "check", &rc);
    CHECK(rc);
    // One-item workgroups cross two dispatch boundaries and a short tail.
    enum { W = 1025, H = 513, N = W*H };
    static cl_uint data[N];
    static unsigned char in[4*N], out[4*N];
    for (int i = 0; i < N; i++) data[i] = i * 2654435761u;
    for (int i = 0; i < 4*N; i++) in[i] = (i*7 + i/256) & 255;
    cl_image_format fmt = {CL_RGBA, CL_UNSIGNED_INT8};
    cl_image_desc desc = {.image_type=CL_MEM_OBJECT_IMAGE2D, .image_width=W, .image_height=H};
    cl_mem a = clCreateBuffer(ctx, CL_MEM_COPY_HOST_PTR, sizeof data, data, &rc);
    CHECK(rc);
    cl_mem b = clCreateImage(ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, &fmt, &desc, in, &rc);
    CHECK(rc);
    cl_mem c = clCreateImage(ctx, CL_MEM_WRITE_ONLY, &fmt, &desc, NULL, &rc);
    CHECK(rc);
    size_t row_pitch, slice_pitch;
    CHECK(clGetImageInfo(b, CL_IMAGE_SLICE_PITCH, sizeof slice_pitch, &slice_pitch, NULL));
    if (slice_pitch != 0) return 1;
    CHECK(clSetKernelArg(k, 0, sizeof a, &a));
    CHECK(clSetKernelArg(k, 1, sizeof b, &b));
    CHECK(clSetKernelArg(k, 2, sizeof c, &c));
    const size_t origin[3] = {0}, region[3] = {W,H,1};
    const size_t offset[2] = {17,23}, local[2] = {1,1};
    cl_event event;
    CHECK(clEnqueueNDRangeKernel(queue, k, 2, offset, region, local, 0, NULL, &event));
    CHECK(clEnqueueReadBuffer(queue, a, CL_TRUE, 0, sizeof data, data, 0, NULL, NULL));
    CHECK(clEnqueueReadImage(queue, c, CL_TRUE, origin, region, 0, 0, out, 0, NULL, NULL));
    cl_ulong previous = 0;
    for (int field = CL_PROFILING_COMMAND_QUEUED; field <= CL_PROFILING_COMMAND_END; field++) {
        cl_ulong stamp;
        CHECK(clGetEventProfilingInfo(event, field, sizeof stamp, &stamp, NULL));
        if (stamp < previous || !stamp) return 1;
        previous = stamp;
    }
    CHECK(clReleaseEvent(event));
    for (cl_uint i = 0; i < N; i++) {
        cl_uint x = i * 2654435761u, divisor = i % 31u + 1u;
        cl_uint y = (x/divisor) ^ (cl_uint)((cl_int)x/(cl_int)divisor) ^ (x%divisor) ^ i;
        int s = (int)(x >> 22) - 256;
        cl_uint clamped = s < 0 ? 0 : s > 255 ? 255 : (cl_uint)s;
        y ^= (x & 0xffffffu) ^ (clamped << 24) ^ (x > 0x7fffffffu ? 0x7fffffffu : x)
             ^ ((x & 65535u) + 1u);
        if (data[i] != y) {
            fprintf(stderr, "Arithmetic error at %u: %u != %u\n", i, data[i], y);
            return 1;
        }
    }
    for (int i = 0; i < 4*N; i++) if (out[i] != in[i^3]) return 1;
    // A 1D array uses origin[1] for its layer, even with a non-zero x.
    desc = (cl_image_desc){.image_type=CL_MEM_OBJECT_IMAGE1D_ARRAY,
                          .image_width=33, .image_array_size=9};
    cl_mem array = clCreateImage(ctx, CL_MEM_READ_WRITE, &fmt, &desc, NULL, &rc);
    CHECK(rc);
    CHECK(clGetImageInfo(array, CL_IMAGE_ROW_PITCH, sizeof row_pitch, &row_pitch, NULL));
    CHECK(clGetImageInfo(array, CL_IMAGE_SLICE_PITCH, sizeof slice_pitch, &slice_pitch, NULL));
    if (row_pitch < 33*4 || slice_pitch != row_pitch) return 1;
    const size_t layer[] = {3,2,0}, size[] = {23,5,1};
    CHECK(clEnqueueWriteImage(queue, array, CL_TRUE, layer, size, 0, 0, in, 0, NULL, NULL));
    CHECK(clEnqueueReadImage(queue, array, CL_TRUE, layer, size, 0, 0, out, 0, NULL, NULL));
    if (memcmp(in, out, 23*5*4)) return 1;
    CHECK(clReleaseMemObject(array));
    if (!has_kgsl()) return 1;
    puts("KGSL OpenCL C 1.2 split grid, division, conversions, profiling, buffer + RGBA images PASS");
    clReleaseMemObject(a);
    clReleaseMemObject(b);
    clReleaseMemObject(c);
    clReleaseKernel(k);
    clReleaseProgram(pr);
    clReleaseCommandQueue(queue);
    clReleaseContext(ctx);
    return 0;
}
