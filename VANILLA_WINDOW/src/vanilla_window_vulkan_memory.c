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

VANILLA_MemoryMode memoryMode = VANILLA_MEMORY_HYBRID;

uint32_t VANILLA_FindMemoryType(VkPhysicalDevice physicalDevice, uint32_t typeFilter, VkMemoryPropertyFlags properties) {
    VkPhysicalDeviceMemoryProperties memProperties;
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProperties);

    for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++) {
        if ((typeFilter & (1 << i)) && (memProperties.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    return 0xFFFFFFFF; 
}

VkDeviceMemory VANILLA_gmmap(const VkMemoryRequirements* requirements, VkMemoryPropertyFlags properties) {
    uint32_t memoryTypeIndex = VANILLA_FindMemoryType(vulkan.physicalDevice, requirements->memoryTypeBits, properties);
    if (memoryTypeIndex == UINT32_MAX) { return VK_NULL_HANDLE; }

    VkMemoryAllocateInfo allocateInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements->size,
        .memoryTypeIndex = memoryTypeIndex
    };

    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (vkAllocateMemory(vulkan.device, &allocateInfo, NULL, &memory) != VK_SUCCESS) { return VK_NULL_HANDLE; }

    VANILLA_profileTrackAllocation(memory, requirements->size, properties);
    return memory;
}

void VANILLA_gmunmap(VkDeviceMemory memory) {
    if (memory != VK_NULL_HANDLE) { VANILLA_profileForgetAllocation(memory); vkFreeMemory( vulkan.device, memory, NULL); }
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_setMemoryMode(VANILLA_MemoryMode _memoryMode) {
    if (didstart) { return VANILLA_WINDOW_ERR_ALREADY_STARTED; }
    memoryMode = _memoryMode;

    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT VANILLA_MemoryMode VANILLA_getMemoryMode(void) { return memoryMode; }
