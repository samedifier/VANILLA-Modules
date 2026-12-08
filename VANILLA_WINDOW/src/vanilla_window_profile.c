/*
 * VANILLA Modules
 * Copyright (C) 2026 Samed
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2 only,
 * as published by the Free Software Foundation.
 * With the VANILLA linking exception: programs that link or load this module may keep
 * their own license (see the LICENSE file).
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * See the LICENSE file for the full license text.
 */

/*
 * Profiling: one value per VANILLA_getProfileValue call (VANILLA_ProfileValue), the last finished frame.
 *
 * - CPU times: measured around the parts of loop() / drawFrame (CLOCK_MONOTONIC), only while profiling is on.
 * - GPU times: timestamp marks in the command buffer. Each mark closes the section it names (time since the
 *   previous mark), so a skipped section reads 0. Results are read after the frame fence (one frame late).
 * - Counts (entities, draws, uploads) and GPU memory are kept all the time: they cost an addition.
 *
 * Written by the module's worker thread, read by the app between turns (ANYCORE never runs both at once).
 */

#include "vanilla_window_vulkan_utils.h"
#include "main.h"

#include <stdlib.h>
#include <time.h>

#define PROFILE_MAX_MARKS 64

static const char* const profileNames[VANILLA_PROFILE_COUNT] = {
    [VANILLA_PROFILE_CPU_TURN_MS]            = "CPU turn (ms)",
    [VANILLA_PROFILE_CPU_GPU_WAIT_MS]        = "CPU GPU wait (ms)",
    [VANILLA_PROFILE_CPU_ANALYZE_MS]         = "CPU analyze (ms)",
    [VANILLA_PROFILE_CPU_ACQUIRE_MS]         = "CPU acquire (ms)",
    [VANILLA_PROFILE_CPU_RECORD_MS]          = "CPU record (ms)",
    [VANILLA_PROFILE_CPU_SUBMIT_MS]          = "CPU submit (ms)",
    [VANILLA_PROFILE_CPU_PRESENT_MS]         = "CPU present (ms)",
    [VANILLA_PROFILE_CPU_WINDOW_MS]          = "CPU window (ms)",
    [VANILLA_PROFILE_GPU_FRAME_MS]           = "GPU frame (ms)",
    [VANILLA_PROFILE_GPU_UPLOAD_MS]          = "GPU upload (ms)",
    [VANILLA_PROFILE_GPU_LIGHTING_MS]        = "GPU lighting (ms)",
    [VANILLA_PROFILE_GPU_ENVIRONMENT_MS]     = "GPU environment (ms)",
    [VANILLA_PROFILE_GPU_DEFORM_MS]          = "GPU deform (ms)",
    [VANILLA_PROFILE_GPU_DEBRIS_MS]          = "GPU debris (ms)",
    [VANILLA_PROFILE_GPU_USER_COMPUTE_MS]    = "GPU user compute (ms)",
    [VANILLA_PROFILE_GPU_SHADOWS_MS]         = "GPU shadows (ms)",
    [VANILLA_PROFILE_GPU_CAPTURES_MS]        = "GPU captures (ms)",
    [VANILLA_PROFILE_GPU_CULLING_MS]         = "GPU culling (ms)",
    [VANILLA_PROFILE_GPU_PIPELINES_MS]       = "GPU pipelines (ms)",
    [VANILLA_PROFILE_GPU_POST_PROCESSING_MS] = "GPU post-processing (ms)",
    [VANILLA_PROFILE_GPU_WINDOW_MS]          = "GPU window (ms)",
    [VANILLA_PROFILE_ENTITIES]               = "Entities",
    [VANILLA_PROFILE_CHANGED_ENTITIES]       = "Changed entities",
    [VANILLA_PROFILE_CHANGED_MODELS]         = "Changed models",
    [VANILLA_PROFILE_DRAW_CALLS]             = "Draw calls",
    [VANILLA_PROFILE_DRAW_COMMANDS]          = "Draw commands",
    [VANILLA_PROFILE_VISIBLE_DRAWS]          = "Visible draws",
    [VANILLA_PROFILE_UPLOAD_BYTES]           = "Upload (bytes)",
    [VANILLA_PROFILE_LIGHTS]                 = "Lights",
    [VANILLA_PROFILE_GPU_MEMORY_DEVICE]      = "GPU memory device (bytes)",
    [VANILLA_PROFILE_GPU_MEMORY_HOST]        = "GPU memory host (bytes)",
    [VANILLA_PROFILE_GPU_ALLOCATIONS]        = "GPU allocations",
    [VANILLA_PROFILE_SWAPCHAIN_REBUILDS]     = "Swapchain rebuilds",
    [VANILLA_PROFILE_FRAMES]                 = "Frames",
};

static bool   profiling = false;
static double current[VANILLA_PROFILE_COUNT];     /* this turn, being filled */
static double published[VANILLA_PROFILE_COUNT];   /* the last finished turn (what the app reads) */
static double gpuPublished[VANILLA_PROFILE_COUNT];/* GPU sections of the last finished GPU frame */

/* GPU timestamps */
static VkQueryPool queryPool = VK_NULL_HANDLE;
static bool        queriesUsable = false;          /* device + queue support timestamps */
static bool        queriesChecked = false;
static double      timestampPeriodMs = 0.0;
static uint64_t    timestampMask = ~0ull;
static uint32_t    markCount = 0;                  /* marks recorded into the frame in flight */
static uint32_t    markSection[PROFILE_MAX_MARKS]; /* section each mark closes (VANILLA_PROFILE_COUNT = start) */
static bool        marksPending = false;

/* GPU memory of the module's allocator */
typedef struct { VkDeviceMemory memory; VkDeviceSize size; bool deviceLocal; } ProfileAllocation;
static ProfileAllocation* allocations = NULL;
static uint32_t allocationCount = 0, allocationCapacity = 0;
static double memoryDevice = 0.0, memoryHost = 0.0;

static uint64_t framesDrawn = 0;
static uint64_t swapchainRebuilds = 0;

double VANILLA_profileNow(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1000000.0;
}

bool VANILLA_profileActive(void) { return profiling; }

void VANILLA_profileAdd(uint32_t value, double amount) {
    if (value < VANILLA_PROFILE_COUNT) { current[value] += amount; }
}

void VANILLA_profileFrameDrawn(void)       { framesDrawn++; }
void VANILLA_profileSwapchainRebuilt(void) { swapchainRebuilds++; }

/* ------------------------------------------------------------------ */
/* GPU memory                                                          */
/* ------------------------------------------------------------------ */

void VANILLA_profileTrackAllocation(VkDeviceMemory memory, VkDeviceSize size, VkMemoryPropertyFlags properties) {
    if (memory == VK_NULL_HANDLE) { return; }
    if (allocationCount == allocationCapacity) {
        const uint32_t capacity = allocationCapacity == 0 ? 256 : allocationCapacity * 2;
        ProfileAllocation* grown = realloc(allocations, sizeof(ProfileAllocation) * capacity);
        if (grown == NULL) { return; }
        allocations = grown;
        allocationCapacity = capacity;
    }
    const bool deviceLocal = (properties & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0 &&
                             (properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0;
    allocations[allocationCount++] = (ProfileAllocation){ memory, size, deviceLocal };
    if (deviceLocal) { memoryDevice += (double)size; } else { memoryHost += (double)size; }
}

void VANILLA_profileForgetAllocation(VkDeviceMemory memory) {
    for (uint32_t i = allocationCount; i-- > 0;) {   /* newest first: short-lived blocks are freed soonest */
        if (allocations[i].memory != memory) { continue; }
        if (allocations[i].deviceLocal) { memoryDevice -= (double)allocations[i].size; }
        else                            { memoryHost   -= (double)allocations[i].size; }
        allocations[i] = allocations[--allocationCount];
        return;
    }
}

/* ------------------------------------------------------------------ */
/* GPU timestamps                                                      */
/* ------------------------------------------------------------------ */

static bool VANILLA_VK_profileQueries(void) {
    if (!queriesChecked) {
        queriesChecked = true;
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(vulkan.physicalDevice, &properties);

        uint32_t familyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(vulkan.physicalDevice, &familyCount, NULL);
        VkQueueFamilyProperties families[32];
        if (familyCount > 32) { familyCount = 32; }
        vkGetPhysicalDeviceQueueFamilyProperties(vulkan.physicalDevice, &familyCount, families);

        const uint32_t family = vulkan.graphicsQueueFamily;
        const uint32_t validBits = family < familyCount ? families[family].timestampValidBits : 0;
        if (validBits == 0 || properties.limits.timestampPeriod <= 0.0f) { return false; }

        timestampPeriodMs = (double)properties.limits.timestampPeriod / 1000000.0;
        timestampMask = validBits >= 64 ? ~0ull : ((1ull << validBits) - 1ull);
        queriesUsable = true;
    }
    if (!queriesUsable) { return false; }

    if (queryPool == VK_NULL_HANDLE) {
        VkQueryPoolCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP,
            .queryCount = PROFILE_MAX_MARKS
        };
        if (vkCreateQueryPool(vulkan.device, &info, NULL, &queryPool) != VK_SUCCESS) {
            queryPool = VK_NULL_HANDLE;
            queriesUsable = false;
            return false;
        }
    }
    return true;
}

/* First thing in the command buffer: reset the pool, mark the start. */
void VANILLA_VK_profileBeginCommands(VkCommandBuffer commandBuffer) {
    markCount = 0;
    marksPending = false;
    if (!profiling || !VANILLA_VK_profileQueries()) { return; }

    vkCmdResetQueryPool(commandBuffer, queryPool, 0, PROFILE_MAX_MARKS);
    vkCmdWriteTimestamp2(commandBuffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, queryPool, 0);
    markSection[0] = VANILLA_PROFILE_COUNT;
    markCount = 1;
    marksPending = true;
}

/* Closes `section`: the GPU time since the previous mark goes to it. Outside or inside rendering. */
void VANILLA_VK_profileMark(VkCommandBuffer commandBuffer, uint32_t section) {
    if (!marksPending || markCount >= PROFILE_MAX_MARKS) { return; }
    vkCmdWriteTimestamp2(commandBuffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, queryPool, markCount);
    markSection[markCount++] = section;
}

/* After the frame fence: the previous frame's marks -> GPU section times. */
void VANILLA_VK_profileCollectGpu(void) {
    if (!marksPending || queryPool == VK_NULL_HANDLE || markCount < 2) { return; }
    marksPending = false;

    uint64_t stamps[PROFILE_MAX_MARKS];
    if (vkGetQueryPoolResults(vulkan.device, queryPool, 0, markCount, sizeof(stamps), stamps, sizeof(uint64_t),
                              VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) { return; }

    for (uint32_t i = 0; i < VANILLA_PROFILE_COUNT; i++) {
        if (i >= VANILLA_PROFILE_GPU_FRAME_MS && i <= VANILLA_PROFILE_GPU_WINDOW_MS) { gpuPublished[i] = 0.0; }
    }
    for (uint32_t k = 1; k < markCount; k++) {
        const uint64_t delta = (stamps[k] - stamps[k - 1]) & timestampMask;
        if (markSection[k] < VANILLA_PROFILE_COUNT) { gpuPublished[markSection[k]] += (double)delta * timestampPeriodMs; }
    }
    gpuPublished[VANILLA_PROFILE_GPU_FRAME_MS] = (double)((stamps[markCount - 1] - stamps[0]) & timestampMask) * timestampPeriodMs;
    gpuPublished[VANILLA_PROFILE_VISIBLE_DRAWS] = (double)VANILLA_VK_cullProfileCollect();
}

/* End of loop(): this turn's values become what the app reads. */
void VANILLA_profileEndTurn(void) {
    for (uint32_t i = 0; i < VANILLA_PROFILE_COUNT; i++) { published[i] = current[i]; current[i] = 0.0; }
    for (uint32_t i = VANILLA_PROFILE_GPU_FRAME_MS; i <= VANILLA_PROFILE_GPU_WINDOW_MS; i++) { published[i] = gpuPublished[i]; }
    published[VANILLA_PROFILE_VISIBLE_DRAWS]      = gpuPublished[VANILLA_PROFILE_VISIBLE_DRAWS];
    published[VANILLA_PROFILE_LIGHTS]             = (double)VANILLA_VK_lightCount();
    published[VANILLA_PROFILE_GPU_MEMORY_DEVICE]  = memoryDevice;
    published[VANILLA_PROFILE_GPU_MEMORY_HOST]    = memoryHost;
    published[VANILLA_PROFILE_GPU_ALLOCATIONS]    = (double)allocationCount;
    published[VANILLA_PROFILE_SWAPCHAIN_REBUILDS] = (double)swapchainRebuilds;
    published[VANILLA_PROFILE_FRAMES]             = (double)framesDrawn;
}

void VANILLA_VK_profileDestroy(void) {
    if (queryPool != VK_NULL_HANDLE) { vkDestroyQueryPool(vulkan.device, queryPool, NULL); queryPool = VK_NULL_HANDLE; }
    marksPending = false;
    free(allocations);
    allocations = NULL;
    allocationCount = allocationCapacity = 0;
}

/* ------------------------------------------------------------------ */
/* API                                                                 */
/* ------------------------------------------------------------------ */

VANILLA_EXPORT void VANILLA_setProfiling(bool on) {
    if (profiling == on) { return; }
    profiling = on;
    if (!on) {   /* times stop; counts and memory stay */
        for (uint32_t i = VANILLA_PROFILE_CPU_TURN_MS; i <= VANILLA_PROFILE_GPU_WINDOW_MS; i++) { gpuPublished[i] = 0.0; published[i] = 0.0; }
        gpuPublished[VANILLA_PROFILE_VISIBLE_DRAWS] = 0.0;
    }
}

VANILLA_EXPORT bool VANILLA_isProfiling(void) { return profiling; }

VANILLA_EXPORT double VANILLA_getProfileValue(uint32_t value) {
    return value < VANILLA_PROFILE_COUNT ? published[value] : 0.0;
}

VANILLA_EXPORT const char* VANILLA_getProfileName(uint32_t value) {
    return value < VANILLA_PROFILE_COUNT ? profileNames[value] : "";
}

VANILLA_EXPORT uint32_t VANILLA_getProfileValueCount(void) { return VANILLA_PROFILE_COUNT; }
