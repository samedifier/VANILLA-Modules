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

#include "vanilla_window_vulkan_utils.h"
#include "main.h"

int VANILLA_VK_drawFrame(void) {
    VkResult result;

    /* A failed swapchain rebuild leaves none: nothing to draw into, loop() tries again next frame. */
    if (vulkan.swapchain == VK_NULL_HANDLE || vulkan.imageCount == 0 || VANILLA_VK_renderTargetsBroken) {
        VANILLA_VK_swapchainOutOfDate = true;
        return 0;
    }

    result = vkWaitForFences(
        vulkan.device,
        1,
        &vulkan.inFlightFence,
        VK_TRUE,
        UINT64_MAX
    );
    if (result != VK_SUCCESS) { return 1; }

    const bool profileTurn = VANILLA_profileActive();
    double profileTime = profileTurn ? VANILLA_profileNow() : 0.0;
#define VANILLA_PROFILE_STEP(value) do { if (profileTurn) { const double now = VANILLA_profileNow(); VANILLA_profileAdd((value), now - profileTime); profileTime = now; } } while (0)

    uint32_t imageIndex;
    result = vkAcquireNextImageKHR(
        vulkan.device,
        vulkan.swapchain,
        UINT64_MAX,
        vulkan.imageAvailableSemaphore,
        VK_NULL_HANDLE,
        &imageIndex
    );
    /* Window size changed under us: skip this frame, loop() recreates the swapchain. SUBOPTIMAL still renders. */
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        VANILLA_VK_swapchainOutOfDate = true;
        return 0;
    }
    if (result == VK_SUBOPTIMAL_KHR) { VANILLA_VK_swapchainOutOfDate = true; }
    else if (result != VK_SUCCESS)   { return 1; }

    result = vkResetFences(vulkan.device, 1, &vulkan.inFlightFence);
    if (result != VK_SUCCESS) { return 1; }

    VANILLA_PROFILE_STEP(VANILLA_PROFILE_CPU_ACQUIRE_MS);
    if(VANILLA_VK_recordCommandBuffer(imageIndex, vulkan.vramActiveCount)) { return 1; }
    VANILLA_PROFILE_STEP(VANILLA_PROFILE_CPU_RECORD_MS);

    VkPipelineStageFlags waitStages[] = {
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
    };

    VkSubmitInfo submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &vulkan.imageAvailableSemaphore,
        .pWaitDstStageMask = waitStages,
        .commandBufferCount = 1,
        .pCommandBuffers = &vulkan.commandBuffers[imageIndex],
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &vulkan.renderFinishedSemaphore
    };

    result = vkQueueSubmit(
        vulkan.graphicsQueue,
        1,
        &submitInfo,
        vulkan.inFlightFence
    );
    if (result != VK_SUCCESS) { return 1; }
    VANILLA_PROFILE_STEP(VANILLA_PROFILE_CPU_SUBMIT_MS);
    VANILLA_profileFrameDrawn();

    VkPresentInfoKHR presentInfo = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &vulkan.renderFinishedSemaphore,
        .swapchainCount = 1,
        .pSwapchains = &vulkan.swapchain,
        .pImageIndices = &imageIndex
    };

    result = vkQueuePresentKHR(vulkan.presentQueue, &presentInfo);
    VANILLA_PROFILE_STEP(VANILLA_PROFILE_CPU_PRESENT_MS);
#undef VANILLA_PROFILE_STEP
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) {
        VANILLA_VK_swapchainOutOfDate = true;
        return 0;
    }
    if (result != VK_SUCCESS) { return 1; }

    return 0;
}