/*
 * VANILLA Modules
 * Copyright (C) 2026 Samed
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2 only,
 * as published by the Free Software Foundation.
 * With the ANYCORE/VANILLA linking exception: programs that link or load this library
 * may keep their own license (see the LICENSE file).
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * See the LICENSE file for the full license text.
 */

/*
 * CAPTURE CAMERAS (v1.2.0)
 *
 * The main camera (main.c, VANILLA_setCamera*) is the one true camera: not an object in the scene, it
 * draws to the window. Capture cameras render offscreen:
 *
 *   own frustum cull (no occlusion: the Hi-Z pyramid is the main camera's depth)
 *   -> masked HDR pipelines into the camera's HDR + depth targets (scene sample count, so the scene
 *      pipelines can draw into them unchanged), sky or clear colour behind the solids
 *   -> tone map (built-in pass, MSAA resolved there) into an 8-bit image in the swapchain format.
 *
 * That 8-bit image sits in a normal texture slot, so CaptureCameraID -> TextureID and any material can
 * show it. VANILLA_readCapture copies it to the CPU (RGBA8).
 *
 * Captures are recorded BEFORE the main camera in the same command buffer: whatever the main camera draws
 * this frame (a UI quad showing the capture) samples the finished image. One frame in flight + the fence
 * waited before recording -> GPU resources can be (re)built while recording.
 *
 * Not drawn by capture cameras in v1.2.0: non-HDR pipelines (UI), the editor grid.
 *
 * Per-camera features (create-info flags, off = cheap path):
 *   VANILLA_CAPTURE_SUN_SHADOWS  own cascades fitted to this camera (same sun, resolution and cascade count as
 *                                the main camera) in its own shadow map; cascade data in the lighting info
 *                                buffer after VANILLA_GPULightingInfo, block = capture slot.
 *   VANILLA_CAPTURE_AERIAL       own 32^3 aerial perspective volume for this camera's view (main camera's
 *                                height in the atmosphere).
 * The scene shaders find them through CameraPush.flags: bits 8..15 = camera index (0 main, 1 + capture slot)
 * into the shadow map / aerial descriptor arrays; NO_SUN_SHADOWS / NO_AERIAL when the camera has none (or
 * there is no shadowed sun / aerial perspective this frame).
 */

#include "vanilla_window_vulkan_utils.h"
#include "vanilla_window_camera.h"
#include "vanilla_math.h"
#include "main.h"

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#define VANILLA_CAPTURE_HDR_FORMAT   VK_FORMAT_R16G16B16A16_SFLOAT
#define VANILLA_CAPTURE_DEPTH_FORMAT VK_FORMAT_D32_SFLOAT
#define VANILLA_CAPTURE_MAX_SIZE     8192u

uint32_t captureCameraLimit = 16;
uint64_t mainCameraPipelineMask = UINT64_MAX;

static bool didSetCaptureCameraLimit = false;

typedef struct {
    VkImage        image;
    VkDeviceMemory memory;
    VkImageView    view;
} VANILLA_CaptureImage;

typedef struct {
    bool used;
    VANILLA_CaptureCameraCreateInfo info;

    VANILLA_CaptureImage hdr;     /* scene sample count */
    VANILLA_CaptureImage depth;   /* scene sample count */
    VANILLA_CaptureImage ldr;     /* 1 sample, swapchain format: the texture */

    uint32_t builtWidth;
    uint32_t builtHeight;
    VkSampleCountFlagBits builtSamples;
    VkFormat builtFormat;
    uint32_t builtGeneration;     /* HDR generation the tone set was written for */

    VkDescriptorSet toneSet;
    uint32_t textureSlot;

    VANILLA_CameraShadowMap shadow;   /* VANILLA_CAPTURE_SUN_SHADOWS */
    bool hasShadow;
    VANILLA_CameraAerial aerial;      /* VANILLA_CAPTURE_AERIAL */
    bool hasAerial;

    bool pending;                 /* ONCE: render in the next frame */
    bool ready;                   /* rendered since the last request / change */
} VANILLA_CaptureCamera;

static VANILLA_CaptureCamera* captures = NULL;
static uint16_t* captureGenerations = NULL;
static uint32_t* captureFreeSlots = NULL;
static uint32_t  captureFreeCount = 0;

static VkDescriptorPool tonePool = VK_NULL_HANDLE;
static uint32_t         tonePoolGeneration = 0;

/* --------------------------------------------------------- */
/* Helpers                                                    */
/* --------------------------------------------------------- */

static bool VANILLA_VK_captureArrays(void) {
    if (captures != NULL) { return true; }
    if (captureCameraLimit == 0) { return false; }

    captures           = VANILLA_mmap(sizeof(VANILLA_CaptureCamera) * captureCameraLimit);
    captureGenerations = VANILLA_mmap(sizeof(uint16_t) * captureCameraLimit);
    captureFreeSlots   = VANILLA_mmap(sizeof(uint32_t) * captureCameraLimit);

    if (captures == VANILLA_MAP_FAILED || captureGenerations == VANILLA_MAP_FAILED || captureFreeSlots == VANILLA_MAP_FAILED) {
        if (captures != VANILLA_MAP_FAILED)           { VANILLA_munmap(captures, sizeof(VANILLA_CaptureCamera) * captureCameraLimit); }
        if (captureGenerations != VANILLA_MAP_FAILED) { VANILLA_munmap(captureGenerations, sizeof(uint16_t) * captureCameraLimit); }
        if (captureFreeSlots != VANILLA_MAP_FAILED)   { VANILLA_munmap(captureFreeSlots, sizeof(uint32_t) * captureCameraLimit); }
        captures = NULL; captureGenerations = NULL; captureFreeSlots = NULL;
        return false;
    }

    /* mmap is zeroed: every handle starts as VK_NULL_HANDLE */
    for (uint32_t i = 0; i < captureCameraLimit; i++) { captureFreeSlots[i] = captureCameraLimit - 1 - i; }
    captureFreeCount = captureCameraLimit;
    return true;
}

static VANILLA_CaptureCamera* VANILLA_VK_resolveCapture(CaptureCameraID id) {
    if (captures == NULL || id.slot >= captureCameraLimit) { return NULL; }
    if (captureGenerations[id.slot] != id.generation || !captures[id.slot].used) { return NULL; }
    return &captures[id.slot];
}

/* Camera index `slot + 1` of the graphics set's shadow / aerial arrays: this camera's own images or the main ones. */
static void VANILLA_VK_writeCaptureSlot(uint32_t slot) {
    const VANILLA_CaptureCamera* c = &captures[slot];

    VkDescriptorImageInfo compare, depth, aerial;
    if (c->used && c->hasShadow) { VANILLA_VK_getCameraShadowImageInfos(&c->shadow, &compare, &depth); }
    if (c->used && c->hasAerial) { VANILLA_VK_getCameraAerialInfo(&c->aerial, &aerial); }

    VANILLA_VK_writeCameraSlotDescriptors(slot + 1,
        (c->used && c->hasShadow) ? &compare : NULL,
        (c->used && c->hasShadow) ? &depth   : NULL,
        (c->used && c->hasAerial) ? &aerial  : NULL);
}

/* Creates / frees the camera's own shadow map and aerial volume to match its flags (app thread, queue idle). */
static void VANILLA_VK_syncCaptureFeatures(uint32_t slot) {
    VANILLA_CaptureCamera* c = &captures[slot];
    const bool wantShadow = c->used && (c->info.flags & VANILLA_CAPTURE_SUN_SHADOWS) != 0;
    const bool wantAerial = c->used && (c->info.flags & VANILLA_CAPTURE_AERIAL) != 0;

    if (wantShadow == c->hasShadow && wantAerial == c->hasAerial) { return; }

    /* The frame in flight may still sample / render them. */
    if (VANILLA_VK_descriptorsCreated()) { vkQueueWaitIdle(vulkan.graphicsQueue); }

    if (!wantShadow && c->hasShadow) { VANILLA_VK_destroyCameraShadowMap(&c->shadow); c->hasShadow = false; }
    if (!wantAerial && c->hasAerial) { VANILLA_VK_destroyCameraAerial(&c->aerial);    c->hasAerial = false; }

    if (wantShadow && !c->hasShadow) {
        c->hasShadow = VANILLA_VK_createCameraShadowMap(&c->shadow) == 0;
        if (!c->hasShadow) { printf("[VANILLA WINDOW] capture camera: no own sun shadows (3D lighting off or out of memory)\n"); }
    }
    if (wantAerial && !c->hasAerial) {
        c->hasAerial = VANILLA_VK_createCameraAerial(&c->aerial) == 0;
        if (!c->hasAerial) { printf("[VANILLA WINDOW] capture camera: no own aerial perspective (no environment or out of memory)\n"); }
    }

    VANILLA_VK_writeCaptureSlot(slot);   /* no-op before the first frame: captureWriteDescriptors then */
}

/* descriptor.c, right after the graphics set was written (first frame). */
void VANILLA_VK_captureWriteDescriptors(void) {
    if (captures == NULL) { return; }
    for (uint32_t i = 0; i < captureCameraLimit; i++) {
        if (captures[i].used && (captures[i].hasShadow || captures[i].hasAerial)) { VANILLA_VK_writeCaptureSlot(i); }
    }
}

static bool VANILLA_VK_validCaptureInfo(const VANILLA_CaptureCameraCreateInfo* info) {
    if (info->width == 0 || info->height == 0) { return false; }
    if (info->width > VANILLA_CAPTURE_MAX_SIZE || info->height > VANILLA_CAPTURE_MAX_SIZE) { return false; }
    if (info->nearPlane <= 0.0f || info->farPlane <= info->nearPlane) { return false; }
    if (info->projection == VANILLA_PROJECTION_PERSPECTIVE && (info->fov <= 0.0f || info->fov >= 180.0f)) { return false; }
    if (info->projection == VANILLA_PROJECTION_ORTHOGRAPHIC && info->orthographicSize <= 0.0f) { return false; }
    if (info->pipelineMask == 0) { return false; }
    return true;
}

static int VANILLA_VK_createCaptureImage(VANILLA_CaptureImage* out, VkFormat format, uint32_t width, uint32_t height,
                                         VkSampleCountFlagBits samples, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
    VkImageCreateInfo imageInfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = { width, height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = samples,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
    if (vkCreateImage(vulkan.device, &imageInfo, NULL, &out->image) != VK_SUCCESS) { out->image = VK_NULL_HANDLE; return 1; }

    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(vulkan.device, out->image, &requirements);
    out->memory = VANILLA_gmmap(&requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (out->memory == VK_NULL_HANDLE) { return 1; }
    if (vkBindImageMemory(vulkan.device, out->image, out->memory, 0) != VK_SUCCESS) { return 1; }

    VkImageViewCreateInfo viewInfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = out->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .subresourceRange = { aspect, 0, 1, 0, 1 }
    };
    if (vkCreateImageView(vulkan.device, &viewInfo, NULL, &out->view) != VK_SUCCESS) { out->view = VK_NULL_HANDLE; return 1; }
    return 0;
}

static void VANILLA_VK_destroyCaptureImage(VANILLA_CaptureImage* image) {
    if (image->view)   { vkDestroyImageView(vulkan.device, image->view, NULL); }
    if (image->image)  { vkDestroyImage(vulkan.device, image->image, NULL); }
    if (image->memory) { VANILLA_gmunmap(image->memory); }
    *image = (VANILLA_CaptureImage){0};
}

/* The camera's texture slot shows the default texture (no image yet / camera destroyed). */
static void VANILLA_VK_captureSlotToDefault(uint32_t slot) {
    VANILLA_Texture* texture = &vulkan.textures[slot];
    texture->image     = vulkan.defaultTexture.image;
    texture->memory    = vulkan.defaultTexture.memory;
    texture->imageView = vulkan.defaultTexture.imageView;
    VANILLA_VK_updateTextureDescriptor(slot);
}

static void VANILLA_VK_releaseCaptureTargets(VANILLA_CaptureCamera* c) {
    VANILLA_VK_destroyCaptureImage(&c->hdr);
    VANILLA_VK_destroyCaptureImage(&c->depth);
    VANILLA_VK_destroyCaptureImage(&c->ldr);
    c->builtWidth = 0;
    c->builtHeight = 0;
}

/* Whole-image colour layout change inside `cmd`. */
static void VANILLA_VK_captureLayout(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                                     VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                                     VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
    VkImageMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = srcStage, .srcAccessMask = srcAccess,
        .dstStageMask = dstStage, .dstAccessMask = dstAccess,
        .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    VkDependencyInfo dependency = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier };
    vkCmdPipelineBarrier2(cmd, &dependency);
}

/* Tone map sets: one pool for every capture camera, rebuilt when the HDR resources were (MSAA change). */
static bool VANILLA_VK_captureTonePool(uint32_t generation) {
    if (tonePool != VK_NULL_HANDLE && tonePoolGeneration == generation) { return true; }

    if (tonePool != VK_NULL_HANDLE) { vkDestroyDescriptorPool(vulkan.device, tonePool, NULL); tonePool = VK_NULL_HANDLE; }
    for (uint32_t i = 0; i < captureCameraLimit; i++) { captures[i].toneSet = VK_NULL_HANDLE; }

    VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, captureCameraLimit };
    VkDescriptorPoolCreateInfo poolInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = captureCameraLimit,
        .poolSizeCount = 1,
        .pPoolSizes = &size
    };
    if (vkCreateDescriptorPool(vulkan.device, &poolInfo, NULL, &tonePool) != VK_SUCCESS) { tonePool = VK_NULL_HANDLE; return false; }

    tonePoolGeneration = generation;
    return true;
}

/*
 * (Re)builds a camera's targets when its size, the scene sample count, the swapchain format or the HDR
 * resources changed. Called while recording (previous frame finished). The new 8-bit image is cleared
 * and left sampled-ready inside `cmd`, so nothing ever samples an undefined image.
 */
static bool VANILLA_VK_buildCaptureTargets(VkCommandBuffer cmd, VANILLA_CaptureCamera* c, uint32_t generation) {
    const VkSampleCountFlagBits samples = VANILLA_VK_msaaSamples();
    const uint32_t width = c->info.width, height = c->info.height;

    const bool targetsCurrent = c->ldr.image != VK_NULL_HANDLE &&
        c->builtWidth == width && c->builtHeight == height &&
        c->builtSamples == samples && c->builtFormat == vulkan.swapchainFormat;

    if (!targetsCurrent) {
        VANILLA_VK_releaseCaptureTargets(c);

        if (VANILLA_VK_createCaptureImage(&c->hdr, VANILLA_CAPTURE_HDR_FORMAT, width, height, samples,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT) ||
            VANILLA_VK_createCaptureImage(&c->depth, VANILLA_CAPTURE_DEPTH_FORMAT, width, height, samples,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT) ||
            VANILLA_VK_createCaptureImage(&c->ldr, vulkan.swapchainFormat, width, height, VK_SAMPLE_COUNT_1_BIT,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            printf("[VANILLA WINDOW] capture camera: target creation failed (%ux%u)\n", width, height);
            VANILLA_VK_releaseCaptureTargets(c);
            VANILLA_VK_captureSlotToDefault(c->textureSlot);
            return false;
        }

        /* Cleared to transparent black, then sampled-ready. */
        VANILLA_VK_captureLayout(cmd, c->ldr.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkClearColorValue black = { .float32 = { 0.0f, 0.0f, 0.0f, 0.0f } };
        const VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cmd, c->ldr.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        VANILLA_VK_captureLayout(cmd, c->ldr.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

        c->builtWidth   = width;
        c->builtHeight  = height;
        c->builtSamples = samples;
        c->builtFormat  = vulkan.swapchainFormat;
        c->builtGeneration = 0;   /* new HDR view: the tone set must be written again */

        VANILLA_Texture* texture = &vulkan.textures[c->textureSlot];
        texture->image     = c->ldr.image;
        texture->memory    = c->ldr.memory;
        texture->imageView = c->ldr.view;
        texture->width     = width;
        texture->height    = height;
        VANILLA_VK_updateTextureDescriptor(c->textureSlot);
    }

    if (c->toneSet == VK_NULL_HANDLE) {
        VkDescriptorSetLayout layout = VANILLA_VK_hdrSetLayout();
        VkDescriptorSetAllocateInfo allocInfo = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = tonePool,
            .descriptorSetCount = 1,
            .pSetLayouts = &layout
        };
        if (vkAllocateDescriptorSets(vulkan.device, &allocInfo, &c->toneSet) != VK_SUCCESS) { c->toneSet = VK_NULL_HANDLE; return false; }
        c->builtGeneration = 0;
    }

    if (c->builtGeneration != generation) {
        VANILLA_VK_writeToneSet(c->toneSet, c->hdr.view);
        c->builtGeneration = generation;
    }

    return true;
}

static void VANILLA_VK_captureViewProj(const VANILLA_CaptureCameraCreateInfo* info, mat4* outViewProj) {
    const float aspect = (float)info->width / (float)info->height;
    mat4 proj = {0}, view;

    if (info->projection == VANILLA_PROJECTION_ORTHOGRAPHIC) {
        const float h = info->orthographicSize, w = h * aspect;
        VANILLA_MATH_orthographic(&proj, -w * 0.5f, w * 0.5f, -h * 0.5f, h * 0.5f, info->nearPlane, info->farPlane);
    } else {
        VANILLA_MATH_perspective(&proj, info->fov * ((float)VANILLA_PI / 180.0f), aspect, info->nearPlane, info->farPlane);
    }

    VANILLA_MATH_lookAt(&view,
        info->position.x, info->position.y, info->position.z,
        info->position.x + info->direction.x, info->position.y + info->direction.y, info->position.z + info->direction.z,
        info->up.x, info->up.y, info->up.z);

    VANILLA_MATH_multiply(outViewProj, &proj, &view);
}

/* --------------------------------------------------------- */
/* Recording (commandbuffer.c, before the main camera)        */
/* --------------------------------------------------------- */

void VANILLA_VK_recordCaptures(VkCommandBuffer cmd) {
    if (captures == NULL || captureFreeCount == captureCameraLimit) { return; }

    const uint32_t generation = VANILLA_VK_hdrGeneration();
    if (generation == 0) { return; }                       /* no HDR pipeline */
    if (!VANILLA_VK_captureTonePool(generation)) { return; }

    for (uint32_t i = 0; i < captureCameraLimit; i++) {
        VANILLA_CaptureCamera* c = &captures[i];
        if (!c->used) { continue; }
        if (c->info.mode != VANILLA_CAPTURE_EVERY_FRAME && !c->pending) { continue; }

        if (!VANILLA_VK_buildCaptureTargets(cmd, c, generation)) { continue; }

        const VANILLA_CaptureCameraCreateInfo* info = &c->info;
        const VkExtent2D extent = { info->width, info->height };

        VANILLA_CapturePass pass = {
            .hdrImage = c->hdr.image,
            .hdrView = c->hdr.view,
            .depthImage = c->depth.image,
            .depthView = c->depth.view,
            .extent = extent,
            .pipelineMask = info->pipelineMask,
            .drawSky = info->background == VANILLA_CAPTURE_BACKGROUND_SKY,
            .direction = info->direction,
            .up = info->up,
            .fov = info->fov * ((float)VANILLA_PI / 180.0f),
            .perspective = info->projection != VANILLA_PROJECTION_ORTHOGRAPHIC
        };

        if (info->background == VANILLA_CAPTURE_BACKGROUND_COLOR) {
            pass.clearColor = (VkClearColorValue){ .float32 = { info->clearColor.x, info->clearColor.y, info->clearColor.z, info->clearColor.w } };
        } else {
            pass.clearColor = (VkClearColorValue){ .float32 = { skyColor.x, skyColor.y, skyColor.z, 1.0f } };
        }

        VANILLA_VK_captureViewProj(info, &pass.push.viewProjection);
        pass.push.aspectRatio = (float)info->width / (float)info->height;
        pass.push.cameraPosition[0] = info->position.x;
        pass.push.cameraPosition[1] = info->position.y;
        pass.push.cameraPosition[2] = info->position.z;

        const VANILLA_CameraView view = {
            .position = info->position,
            .direction = info->direction,
            .up = info->up,
            .fov = pass.fov,
            .aspect = pass.push.aspectRatio,
            .orthographic = !pass.perspective,
            .orthographicSize = info->orthographicSize,
            .nearPlane = info->nearPlane,
            .farPlane = info->farPlane
        };

        /* Camera index for the shader's shadow / aerial arrays and cascade blocks. */
        uint32_t flags = (i + 1u) << 8;

        /* Own sun cascades: depth layers now, cascade block into the lighting info buffer. */
        VANILLA_GPUCameraCascades cascades;
        if (c->hasShadow && VANILLA_VK_recordCameraShadows(cmd, &c->shadow, &view, &cascades)) {
            const VkBuffer lightingInfo = VANILLA_VK_getLightingInfoBuffer();
            const VkDeviceSize offset = VANILLA_LIGHTINGINFO_CAPTURE_OFFSET + (VkDeviceSize)i * sizeof(VANILLA_GPUCameraCascades);

            vkCmdUpdateBuffer(cmd, lightingInfo, offset, sizeof(cascades), &cascades);

            VkBufferMemoryBarrier2 written = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = lightingInfo,
                .offset = offset,
                .size = sizeof(cascades)
            };
            VkDependencyInfo dependency = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &written };
            vkCmdPipelineBarrier2(cmd, &dependency);
        } else {
            flags |= VANILLA_CAMERAPUSH_NO_SUN_SHADOWS;
        }

        /* Own aerial perspective volume. */
        if (!(c->hasAerial && VANILLA_VK_recordCameraAerial(cmd, &c->aerial, &view))) {
            flags |= VANILLA_CAMERAPUSH_NO_AERIAL;
        }

        pass.push.flags = flags;

        VANILLA_VK_cullPassEx(cmd, &pass.push.viewProjection, false, false);
        VANILLA_VK_recordCaptureScene(cmd, &pass);

        /* Tone map into the 8-bit image (sampled-ready afterwards). */
        VANILLA_VK_colorBarrier(cmd, c->ldr.image, true);
        VANILLA_VK_beginFullscreenExtent(cmd, c->ldr.view, extent);
        VANILLA_VK_recordToneMapSet(cmd, c->toneSet, extent);
        vkCmdEndRendering(cmd);
        VANILLA_VK_colorBarrier(cmd, c->ldr.image, false);

        c->pending = false;
        c->ready = true;
    }
}

/* Shutdown (main.c), device still alive: before the textures / HDR resources go. */
void VANILLA_VK_destroyCaptures(void) {
    if (captures == NULL) { return; }

    vkDeviceWaitIdle(vulkan.device);

    for (uint32_t i = 0; i < captureCameraLimit; i++) {
        VANILLA_CaptureCamera* c = &captures[i];
        if (!c->used) { continue; }

        VANILLA_VK_releaseCaptureTargets(c);
        if (c->hasShadow) { VANILLA_VK_destroyCameraShadowMap(&c->shadow); c->hasShadow = false; }
        if (c->hasAerial) { VANILLA_VK_destroyCameraAerial(&c->aerial);    c->hasAerial = false; }

        VANILLA_Texture* texture = &vulkan.textures[c->textureSlot];
        texture->image        = vulkan.defaultTexture.image;
        texture->memory       = vulkan.defaultTexture.memory;
        texture->imageView    = vulkan.defaultTexture.imageView;
        texture->isValid      = false;
        texture->captureOwned = false;
        c->used = false;
    }

    if (tonePool != VK_NULL_HANDLE) { vkDestroyDescriptorPool(vulkan.device, tonePool, NULL); tonePool = VK_NULL_HANDLE; }

    VANILLA_munmap(captures, sizeof(VANILLA_CaptureCamera) * captureCameraLimit);
    VANILLA_munmap(captureGenerations, sizeof(uint16_t) * captureCameraLimit);
    VANILLA_munmap(captureFreeSlots, sizeof(uint32_t) * captureCameraLimit);
    captures = NULL; captureGenerations = NULL; captureFreeSlots = NULL;
    captureFreeCount = 0;
}

/* --------------------------------------------------------- */
/* API                                                        */
/* --------------------------------------------------------- */

VANILLA_EXPORT void VANILLA_setCaptureCameraLimit(uint32_t limit) {
    if (didstart || didSetCaptureCameraLimit || captures != NULL) { return; }
    captureCameraLimit = limit == 0 ? 1 : limit;
    didSetCaptureCameraLimit = true;
}

/* Is the window's colour format sRGB? readCapture bytes are what the window shows: upload them as an
   sRGB texture with an sRGB swapchain, UNORM otherwise, and a UI quad shows them unchanged. */
VANILLA_EXPORT bool VANILLA_isSwapchainSRGB(void) {
    switch (vulkan.swapchainFormat) {
        case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return true;
        default: return false;
    }
}

VANILLA_EXPORT void VANILLA_setMainCameraPipelineMask(uint64_t mask) { mainCameraPipelineMask = mask; }
VANILLA_EXPORT uint64_t VANILLA_getMainCameraPipelineMask(void)      { return mainCameraPipelineMask; }

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_createCaptureCamera(const VANILLA_CaptureCameraCreateInfo* info, CaptureCameraID* outID) {
    if (!didstart) { return VANILLA_WINDOW_ERR_DIDNT_START; }
    if (info == NULL || outID == NULL) { return VANILLA_WINDOW_ERR_NULL_POINTER; }
    if (!VANILLA_VK_validCaptureInfo(info)) { return VANILLA_WINDOW_ERR_INVALID_ARGUMENT; }
    if (VANILLA_VK_hdrGeneration() == 0) { return VANILLA_WINDOW_ERR_CAPTURE_UNSUPPORTED; }
    if (!VANILLA_VK_captureArrays()) { return VANILLA_WINDOW_ERR_ALLOC_FAILED; }
    if (captureFreeCount == 0 || vulkan.textureFreeSlotCount == 0) { return VANILLA_WINDOW_ERR_CAPACITY_REACHED; }

    const uint32_t slot = captureFreeSlots[--captureFreeCount];
    VANILLA_CaptureCamera* c = &captures[slot];
    *c = (VANILLA_CaptureCamera){0};

    c->used = true;
    c->info = *info;
    c->pending = true;          /* first image in the next frame (both modes) */

    /* Its texture slot: the default texture until the first frame builds the image. */
    c->textureSlot = vulkan.textureFreeSlots[--vulkan.textureFreeSlotCount];
    VANILLA_Texture* texture = &vulkan.textures[c->textureSlot];
    texture->isValid      = true;
    texture->captureOwned = true;
    texture->width        = info->width;
    texture->height       = info->height;
    texture->mipLevels    = 1;
    vulkan.textureGenerations[c->textureSlot]++;

    VANILLA_VK_syncCaptureFeatures(slot);   /* own shadow map / aerial volume when the flags ask for them */

    *outID = (CaptureCameraID){ slot, ++captureGenerations[slot] };
    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_destroyCaptureCamera(CaptureCameraID id) {
    if (!didstart) { return VANILLA_WINDOW_ERR_DIDNT_START; }
    VANILLA_CaptureCamera* c = VANILLA_VK_resolveCapture(id);
    if (c == NULL) { return VANILLA_WINDOW_ERR_INVALID_CAPTURE; }

    /* The frame in flight may still render into / sample it. */
    if (VANILLA_VK_descriptorsCreated()) { vkQueueWaitIdle(vulkan.graphicsQueue); }

    VANILLA_VK_releaseCaptureTargets(c);
    if (c->toneSet != VK_NULL_HANDLE && tonePool != VK_NULL_HANDLE) { vkFreeDescriptorSets(vulkan.device, tonePool, 1, &c->toneSet); }

    const bool hadFeatures = c->hasShadow || c->hasAerial;
    if (c->hasShadow) { VANILLA_VK_destroyCameraShadowMap(&c->shadow); c->hasShadow = false; }
    if (c->hasAerial) { VANILLA_VK_destroyCameraAerial(&c->aerial);    c->hasAerial = false; }
    if (hadFeatures) { c->used = false; VANILLA_VK_writeCaptureSlot(id.slot); }   /* back to the main camera's images */

    VANILLA_VK_captureSlotToDefault(c->textureSlot);
    VANILLA_Texture* texture = &vulkan.textures[c->textureSlot];
    texture->isValid      = false;
    texture->captureOwned = false;
    vulkan.textureFreeSlots[vulkan.textureFreeSlotCount++] = c->textureSlot;

    *c = (VANILLA_CaptureCamera){0};
    captureGenerations[id.slot]++;
    captureFreeSlots[captureFreeCount++] = id.slot;
    return VANILLA_WINDOW_SUCCESS;
}

/* New pose / lens / size / mask / background. ONCE cameras render again only after requestCapture. */
VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_setCaptureCamera(CaptureCameraID id, const VANILLA_CaptureCameraCreateInfo* info) {
    VANILLA_CaptureCamera* c = VANILLA_VK_resolveCapture(id);
    if (c == NULL) { return VANILLA_WINDOW_ERR_INVALID_CAPTURE; }
    if (info == NULL) { return VANILLA_WINDOW_ERR_NULL_POINTER; }
    if (!VANILLA_VK_validCaptureInfo(info)) { return VANILLA_WINDOW_ERR_INVALID_ARGUMENT; }

    c->info = *info;
    c->ready = false;   /* the image shows the old settings until the next render */

    VANILLA_VK_syncCaptureFeatures(id.slot);
    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_requestCapture(CaptureCameraID id) {
    VANILLA_CaptureCamera* c = VANILLA_VK_resolveCapture(id);
    if (c == NULL) { return VANILLA_WINDOW_ERR_INVALID_CAPTURE; }

    c->pending = true;
    c->ready = false;
    return VANILLA_WINDOW_SUCCESS;
}

/* Rendered since it was created / last requested / last changed (a frame after requestCapture). */
VANILLA_EXPORT bool VANILLA_isCaptureReady(CaptureCameraID id) {
    VANILLA_CaptureCamera* c = VANILLA_VK_resolveCapture(id);
    return c != NULL && c->ready;
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_getCaptureTexture(CaptureCameraID id, TextureID* outTexture) {
    VANILLA_CaptureCamera* c = VANILLA_VK_resolveCapture(id);
    if (c == NULL) { return VANILLA_WINDOW_ERR_INVALID_CAPTURE; }
    if (outTexture == NULL) { return VANILLA_WINDOW_ERR_NULL_POINTER; }

    *outTexture = (TextureID){ c->textureSlot, vulkan.textureGenerations[c->textureSlot] };
    return VANILLA_WINDOW_SUCCESS;
}

/*
 * Copies the last rendered image to `outRGBA` (width * height * 4 bytes, RGBA8, rows top to bottom, colour
 * as stored: sRGB-encoded with an sRGB swapchain). Blocks until the GPU is done (thumbnails, screenshots).
 */
VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_readCapture(CaptureCameraID id, void* outRGBA, uint64_t size) {
    if (!didstart) { return VANILLA_WINDOW_ERR_DIDNT_START; }
    VANILLA_CaptureCamera* c = VANILLA_VK_resolveCapture(id);
    if (c == NULL) { return VANILLA_WINDOW_ERR_INVALID_CAPTURE; }
    if (outRGBA == NULL) { return VANILLA_WINDOW_ERR_NULL_POINTER; }
    if (!c->ready || c->ldr.image == VK_NULL_HANDLE) { return VANILLA_WINDOW_ERR_CAPTURE_NOT_READY; }

    const uint32_t width = c->builtWidth, height = c->builtHeight;
    const uint64_t bytes = (uint64_t)width * height * 4u;
    if (size < bytes) { return VANILLA_WINDOW_ERR_INVALID_ARGUMENT; }

    bool swapRB;
    switch (c->builtFormat) {
        case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM: swapRB = true;  break;
        case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_R8G8B8A8_UNORM: swapRB = false; break;
        default: return VANILLA_WINDOW_ERR_CAPTURE_UNSUPPORTED;   /* not an 8-bit RGBA swapchain */
    }

    VkBufferCreateInfo bufferInfo = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    VkBuffer staging = VK_NULL_HANDLE;
    if (vkCreateBuffer(vulkan.device, &bufferInfo, NULL, &staging) != VK_SUCCESS) { return VANILLA_WINDOW_ERR_ALLOC_FAILED; }

    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(vulkan.device, staging, &requirements);
    VkDeviceMemory memory = VANILLA_gmmap(&requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (memory == VK_NULL_HANDLE || vkBindBufferMemory(vulkan.device, staging, memory, 0) != VK_SUCCESS) {
        if (memory != VK_NULL_HANDLE) { VANILLA_gmunmap(memory); }
        vkDestroyBuffer(vulkan.device, staging, NULL);
        return VANILLA_WINDOW_ERR_ALLOC_FAILED;
    }

    VANILLA_WINDOW_RESULT result = VANILLA_WINDOW_SUCCESS;
    VkCommandBuffer cmd = VANILLA_VK_beginSingleTimeCommands();

    if (cmd == VK_NULL_HANDLE) {
        result = VANILLA_WINDOW_ERR_ALLOC_FAILED;
    } else {
        VANILLA_VK_captureLayout(cmd, c->ldr.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);

        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { width, height, 1 }
        };
        vkCmdCopyImageToBuffer(cmd, c->ldr.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &region);

        VANILLA_VK_captureLayout(cmd, c->ldr.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_NONE,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

        if (VANILLA_VK_endSingleTimeCommands(cmd)) { result = VANILLA_WINDOW_ERR_ALLOC_FAILED; }   /* waits for the queue */
    }

    if (result == VANILLA_WINDOW_SUCCESS) {
        void* mapped = NULL;
        if (vkMapMemory(vulkan.device, memory, 0, bytes, 0, &mapped) != VK_SUCCESS) {
            result = VANILLA_WINDOW_ERR_ALLOC_FAILED;
        } else {
            const uint8_t* src = (const uint8_t*)mapped;
            uint8_t* dst = (uint8_t*)outRGBA;
            if (swapRB) {
                for (uint64_t i = 0; i < bytes; i += 4) {
                    dst[i + 0] = src[i + 2];
                    dst[i + 1] = src[i + 1];
                    dst[i + 2] = src[i + 0];
                    dst[i + 3] = src[i + 3];
                }
            } else {
                memcpy(dst, src, bytes);
            }
            vkUnmapMemory(vulkan.device, memory);
        }
    }

    vkDestroyBuffer(vulkan.device, staging, NULL);
    VANILLA_gmunmap(memory);
    return result;
}
