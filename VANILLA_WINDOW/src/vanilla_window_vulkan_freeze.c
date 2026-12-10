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
 * Frozen window content (VANILLA_setWindowContentFrozen): a preview while the window changes size, e.g. snapping to
 * maximized while the title bar is still dragged.
 *
 * Freezing copies the next finished frame (before the rounded corners pass) into a snapshot image. From then on every
 * frame is still recorded as usual (uploads must not be lost), but the swapchain image is overwritten at the end:
 * cleared to one colour and the snapshot copied at the SCREEN position it had when it was taken. So the window can grow
 * around it while the app's UI stays where it was; unfreezing shows the app's real frame again.
 * One frame in flight (drawFrame waits the fence before recording) -> the snapshot can be freed while recording.
 */

#include "vanilla_window_vulkan_utils.h"
#include "vanilla_window_glfw.h"
#include <stdint.h>
#include <stdbool.h>
#include <math.h>

static bool           freezeRequested = false;   /* VANILLA_setWindowContentFrozen */
static bool           frozen = false;            /* snapshot taken, frames show it */
static float          freezeColor[3] = { 0.0f, 0.0f, 0.0f };   /* sRGB 0..1 */

static VkImage        snapshot = VK_NULL_HANDLE;
static VkDeviceMemory snapshotMemory = VK_NULL_HANDLE;
static VkExtent2D     snapshotExtent;
static VkFormat       snapshotFormat = VK_FORMAT_UNDEFINED;
static int            snapshotScreenX, snapshotScreenY;   /* window position when it was taken */

/* Before / after start. frozen = true: the next frame becomes the snapshot (VANILLA_isWindowContentFrozen turns true
 * once it was taken); r, g, b = sRGB colour of the area around it. false: normal frames again from the next one. */
VANILLA_EXPORT void VANILLA_setWindowContentFrozen(bool on, float r, float g, float b) {
    freezeRequested = on;
    freezeColor[0] = r; freezeColor[1] = g; freezeColor[2] = b;
}

VANILLA_EXPORT bool VANILLA_isWindowContentFrozen(void) {
    return freezeRequested && frozen;
}

static void destroySnapshot(void) {
    if (snapshot != VK_NULL_HANDLE)       { vkDestroyImage(vulkan.device, snapshot, NULL); }
    if (snapshotMemory != VK_NULL_HANDLE) { VANILLA_gmunmap(snapshotMemory); }
    snapshot = VK_NULL_HANDLE;
    snapshotMemory = VK_NULL_HANDLE;
    snapshotFormat = VK_FORMAT_UNDEFINED;
}

void VANILLA_VK_destroyFreeze(void) {
    destroySnapshot();
    frozen = false;
}

static bool createSnapshot(void) {
    VkImageCreateInfo imageInfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = vulkan.swapchainFormat,
        .extent = { vulkan.swapchainExtent.width, vulkan.swapchainExtent.height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
    if (vkCreateImage(vulkan.device, &imageInfo, NULL, &snapshot) != VK_SUCCESS) { snapshot = VK_NULL_HANDLE; return false; }

    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(vulkan.device, snapshot, &requirements);
    snapshotMemory = VANILLA_gmmap(&requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (snapshotMemory == VK_NULL_HANDLE || vkBindImageMemory(vulkan.device, snapshot, snapshotMemory, 0) != VK_SUCCESS) {
        destroySnapshot();
        return false;
    }
    snapshotExtent = vulkan.swapchainExtent;
    snapshotFormat = vulkan.swapchainFormat;
    return true;
}

static void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
                    VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
    VkImageMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = srcStage, .srcAccessMask = srcAccess,
        .dstStageMask = dstStage, .dstAccessMask = dstAccess,
        .oldLayout = oldLayout, .newLayout = newLayout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    VkDependencyInfo dependency = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b };
    vkCmdPipelineBarrier2(cmd, &dependency);
}

static float srgbToLinear(float c) {
    return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
}

static bool swapchainIsSRGB(void) {
    switch (vulkan.swapchainFormat) {
        case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return true;
        default: return false;
    }
}

#define ATTACHMENT_STAGE  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT
#define ATTACHMENT_ACCESS (VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT)
#define COPY_STAGE        VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT

/* After the frame's own drawing, before the corners pass. Swapchain image in COLOR_ATTACHMENT_OPTIMAL in and out. */
void VANILLA_VK_recordFreeze(VkCommandBuffer cmd, uint32_t imageIndex) {
    if (!freezeRequested) {
        if (snapshot != VK_NULL_HANDLE) { destroySnapshot(); }
        frozen = false;
        return;
    }
    if (!vulkan.swapchainTransfer) { return; }   /* swapchain without transfer usage: no preview */

    VkImage target = vulkan.images[imageIndex];

    if (!frozen) {   /* take this frame */
        if (snapshot != VK_NULL_HANDLE) { destroySnapshot(); }
        if (!createSnapshot()) {
            /* No GPU memory for the snapshot: frozen without one (frames stay normal), so the app waiting on
               isWindowContentFrozen (snap preview) goes on instead of waiting forever. */
            printf("[VANILLA] frozen window content: snapshot image failed, showing live frames\n");
            glfwGetWindowPos(g_glfw.window, &snapshotScreenX, &snapshotScreenY);
            frozen = true;
            return;
        }

        barrier(cmd, target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                ATTACHMENT_STAGE, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, COPY_STAGE, VK_ACCESS_2_TRANSFER_READ_BIT);
        barrier(cmd, snapshot, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, COPY_STAGE, VK_ACCESS_2_TRANSFER_WRITE_BIT);

        VkImageCopy region = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .extent = { snapshotExtent.width, snapshotExtent.height, 1 }
        };
        vkCmdCopyImage(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, snapshot, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        barrier(cmd, snapshot, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                COPY_STAGE, VK_ACCESS_2_TRANSFER_WRITE_BIT, COPY_STAGE, VK_ACCESS_2_TRANSFER_READ_BIT);
        barrier(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                COPY_STAGE, VK_ACCESS_2_TRANSFER_READ_BIT, ATTACHMENT_STAGE, ATTACHMENT_ACCESS);

        glfwGetWindowPos(g_glfw.window, &snapshotScreenX, &snapshotScreenY);
        frozen = true;
        return;
    }

    if (snapshot == VK_NULL_HANDLE) { return; }   /* frozen without a snapshot (out of memory): live frames */

    /* Frozen: one colour + the snapshot where it was on the screen. */
    barrier(cmd, target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            ATTACHMENT_STAGE, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, COPY_STAGE, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    const bool srgb = swapchainIsSRGB();
    VkClearColorValue color = { .float32 = {
        srgb ? srgbToLinear(freezeColor[0]) : freezeColor[0],
        srgb ? srgbToLinear(freezeColor[1]) : freezeColor[1],
        srgb ? srgbToLinear(freezeColor[2]) : freezeColor[2], 1.0f } };
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);

    if (snapshotFormat == vulkan.swapchainFormat) {
        int windowX = 0, windowY = 0;
        glfwGetWindowPos(g_glfw.window, &windowX, &windowY);

        /* Snapshot rectangle in the current window, clipped to the swapchain image. */
        int dstX = snapshotScreenX - windowX, dstY = snapshotScreenY - windowY;
        int srcX = 0, srcY = 0;
        int w = (int)snapshotExtent.width, h = (int)snapshotExtent.height;
        if (dstX < 0) { srcX = -dstX; w += dstX; dstX = 0; }
        if (dstY < 0) { srcY = -dstY; h += dstY; dstY = 0; }
        if (dstX + w > (int)vulkan.swapchainExtent.width)  { w = (int)vulkan.swapchainExtent.width  - dstX; }
        if (dstY + h > (int)vulkan.swapchainExtent.height) { h = (int)vulkan.swapchainExtent.height - dstY; }

        if (w > 0 && h > 0) {
            barrier(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    COPY_STAGE, VK_ACCESS_2_TRANSFER_WRITE_BIT, COPY_STAGE, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkImageCopy region = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .srcOffset = { srcX, srcY, 0 },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .dstOffset = { dstX, dstY, 0 },
                .extent = { (uint32_t)w, (uint32_t)h, 1 }
            };
            vkCmdCopyImage(cmd, snapshot, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        }
    }

    barrier(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            COPY_STAGE, VK_ACCESS_2_TRANSFER_WRITE_BIT, ATTACHMENT_STAGE, ATTACHMENT_ACCESS);
}
