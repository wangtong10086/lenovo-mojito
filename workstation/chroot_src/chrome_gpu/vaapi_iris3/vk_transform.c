// SPDX-License-Identifier: Apache-2.0
#include "vk_transform.h"
#include "rgb_layout.h"
#include "transform_spv.h"

#include <stdlib.h>

struct MojitoTransform {
    VkDevice dev;
    VkDescriptorSetLayout descriptors;
    VkPipelineLayout layout;
    VkPipeline pipeline;
    PFN_vkDestroyPipeline destroy_pipeline;
    PFN_vkDestroyPipelineLayout destroy_layout;
    PFN_vkDestroyDescriptorSetLayout destroy_descriptors;
    PFN_vkCmdPushConstants push;
    PFN_vkCmdPushDescriptorSetKHR bind;
    PFN_vkCmdBindPipeline pipeline_bind;
    PFN_vkCmdDispatch dispatch;
    PFN_vkCmdPipelineBarrier barrier;
};

void mojito_transform_destroy(MojitoTransform *t) {
    if (!t) return;
    if (t->pipeline) t->destroy_pipeline(t->dev, t->pipeline, NULL);
    if (t->layout) t->destroy_layout(t->dev, t->layout, NULL);
    if (t->descriptors) t->destroy_descriptors(t->dev, t->descriptors, NULL);
    free(t);
}

MojitoTransform *mojito_transform_create(VkDevice dev, PFN_vkGetDeviceProcAddr get) {
    MojitoTransform *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->dev = dev;
#define PROC(fn) ((PFN_##fn)get(dev, #fn))
    PFN_vkCreateDescriptorSetLayout descriptors = PROC(vkCreateDescriptorSetLayout);
    PFN_vkCreatePipelineLayout layout = PROC(vkCreatePipelineLayout);
    PFN_vkCreateShaderModule shader = PROC(vkCreateShaderModule);
    PFN_vkDestroyShaderModule destroy = PROC(vkDestroyShaderModule);
    PFN_vkCreateComputePipelines compute = PROC(vkCreateComputePipelines);
    t->destroy_pipeline = PROC(vkDestroyPipeline);
    t->destroy_layout = PROC(vkDestroyPipelineLayout);
    t->destroy_descriptors = PROC(vkDestroyDescriptorSetLayout);
    t->push = PROC(vkCmdPushConstants);
    t->bind = PROC(vkCmdPushDescriptorSetKHR);
    t->pipeline_bind = PROC(vkCmdBindPipeline);
    t->dispatch = PROC(vkCmdDispatch);
    t->barrier = PROC(vkCmdPipelineBarrier);
#undef PROC
    if (!descriptors || !layout || !shader || !destroy || !compute ||
        !t->destroy_pipeline || !t->destroy_layout || !t->destroy_descriptors ||
        !t->push || !t->bind || !t->pipeline_bind || !t->dispatch || !t->barrier)
        goto fail;

    VkDescriptorSetLayoutBinding bindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
        .bindingCount = 2, .pBindings = bindings,
    };
    if (descriptors(dev, &ds, NULL, &t->descriptors) != VK_SUCCESS) goto fail;
    VkPushConstantRange range = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(TransformPlane) };
    VkPipelineLayoutCreateInfo pl = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &t->descriptors,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &range,
    };
    if (layout(dev, &pl, NULL, &t->layout) != VK_SUCCESS) goto fail;
    VkShaderModuleCreateInfo sm = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(mojito_transform_spv), .pCode = mojito_transform_spv,
    };
    VkShaderModule module;
    if (shader(dev, &sm, NULL, &module) != VK_SUCCESS) goto fail;
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = t->layout,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main",
        },
    };
    VkResult result = compute(dev, VK_NULL_HANDLE, 1, &ci, NULL, &t->pipeline);
    destroy(dev, module, NULL);
    if (result == VK_SUCCESS) return t;
fail:
    mojito_transform_destroy(t);
    return NULL;
}

/* Only full, word-aligned, one-to-one transforms are submitted. Use the
 * CPU path for arbitrary rectangles, resampling and format conversion. */
unsigned mojito_transform_planes(TransformPlane planes[2], const MojitoSurface *src,
                                 const MojitoSurface *dst, const VAProcPipelineParameterBuffer *p) {
    const bool rgb = rgb_layout(src->fourcc) != NULL;
    if ((!rgb && src->fourcc != VA_FOURCC_NV12 && src->fourcc != VA_FOURCC_P010) ||
        src->fourcc != dst->fourcc || src->dmabuf_ino == dst->dmabuf_ino ||
        !src->dmabuf_ino || !dst->dmabuf_ino ||
        ((src->stride | dst->stride) & 3) || ((src->dmabuf_size | dst->dmabuf_size) & 3) ||
        src->dmabuf_size > (128u << 20) || dst->dmabuf_size > (128u << 20))
        return 0;
    const VARectangle *from = p->surface_region, *to = p->output_region;
    if ((from && (from->x || from->y)) || (to && (to->x || to->y))) return 0;
    unsigned sw = from ? from->width : src->crop_w ? src->crop_w : src->width;
    unsigned sh = from ? from->height : src->crop_h ? src->crop_h : src->height;
    unsigned dw = to ? to->width : dst->width, dh = to ? to->height : dst->height;
    unsigned rot = p->rotation_state;
    if (rot > VA_ROTATION_270 || (!rot && !p->mirror_state) || p->mirror_state > VA_MIRROR_VERTICAL ||
        !sw || !sh || sw > 8192 || sh > 8192 || sw > src->width || sh > src->height ||
        dw != dst->width || dh != dst->height ||
        sw != (rot & 1 ? dh : dw) || sh != (rot & 1 ? dw : dh) ||
        (!rgb && ((sw | sh) & 1)))
        return 0;

    bool flip_x = (rot == VA_ROTATION_90 || rot == VA_ROTATION_180) !=
                  (p->mirror_state == VA_MIRROR_HORIZONTAL);
    bool flip_y = (rot == VA_ROTATION_180 || rot == VA_ROTATION_270) !=
                  (p->mirror_state == VA_MIRROR_VERTICAL);
    unsigned count = rgb ? 1 : 2;
    unsigned sample = rgb ? 4 : src->fourcc == VA_FOURCC_P010 ? 2 : 1;
    for (unsigned i = 0; i < count; ++i) {
        unsigned a = i ? src->uv_offset : 0, b = i ? dst->uv_offset : 0;
        unsigned w = sw >> i, h = sh >> i;
        unsigned bytes = sample << i, pixels = 4 / bytes;
        unsigned lines = rot & 1 ? pixels : 1;
        if (((a | b) & 3) || w % pixels || h % lines ||
            src->stride < sw * sample || dst->stride < dw * sample ||
            a + (uint64_t)src->stride * h > src->dmabuf_size ||
            b + (uint64_t)dst->stride * (dh >> i) > dst->dmabuf_size ||
            (i && (a < (uint64_t)src->stride * sh || b < (uint64_t)dst->stride * dh)))
            return 0;
        planes[i] = (TransformPlane) {
            .in_base = a / 4, .in_stride = src->stride / 4,
            .out_base = b / 4, .out_stride = dst->stride / 4,
            .nx = w / pixels, .ny = h / lines, .bytes = bytes,
            .flags = (rot & 1) | (flip_x << 1) | (flip_y << 2),
        };
    }
    return count;
}

void mojito_transform_record(MojitoTransform *t, VkCommandBuffer cmd,
                             const VkDescriptorBufferInfo bufs[2],
                             const TransformPlane planes[2], unsigned count) {
    VkWriteDescriptorSet writes[2] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &bufs[i];
    }
    VkMemoryBarrier dep = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
    };
    t->barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &dep, 0, NULL, 0, NULL);
    t->pipeline_bind(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, t->pipeline);
    t->bind(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, t->layout, 0, 2, writes);
    for (unsigned i = 0; i < count; ++i) {
        t->push(cmd, t->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(planes[i]), &planes[i]);
        /* Keep in sync with the 8x32 and 64x4 mappings in transform.comp. */
        if (planes[i].flags & 1u)
            t->dispatch(cmd, (planes[i].nx + 7) / 8, (planes[i].ny + 31) / 32, 1);
        else
            t->dispatch(cmd, (planes[i].nx + 63) / 64, (planes[i].ny + 3) / 4, 1);
    }
    dep.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    dep.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    t->barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
               0, 1, &dep, 0, NULL, 0, NULL);
}
