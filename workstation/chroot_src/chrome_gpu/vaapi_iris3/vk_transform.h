// SPDX-License-Identifier: Apache-2.0
#ifndef MOJITO_VK_TRANSFORM_H
#define MOJITO_VK_TRANSFORM_H

#include "vaapi_driver.h"
#include <vulkan/vulkan.h>

typedef struct MojitoTransform MojitoTransform;

MojitoTransform *mojito_transform_create(VkDevice dev, PFN_vkGetDeviceProcAddr get);
void mojito_transform_destroy(MojitoTransform *t);

typedef struct {
    uint32_t in_base, in_stride, out_base, out_stride;
    uint32_t nx, ny, bytes, flags;
} TransformPlane;

unsigned mojito_transform_planes(TransformPlane planes[2], const MojitoSurface *src,
                                 const MojitoSurface *dst, const VAProcPipelineParameterBuffer *p);
void mojito_transform_record(MojitoTransform *t, VkCommandBuffer cmd,
                             const VkDescriptorBufferInfo bufs[2],
                             const TransformPlane planes[2], unsigned count);
#endif
