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

VANILLA_PostProcessingCreateInfo* postProcessingInfos = NULL;
bool enablePostProcessing = false;

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_configurePostProcessing(const VANILLA_PostProcessingCreateInfo* infos, uint16_t count) {
    if (didstart == true) { return VANILLA_WINDOW_ERR_ALREADY_STARTED; }
    if (postProcessingInfos != NULL || count == 0) { return VANILLA_WINDOW_SUCCESS; }
    if (infos == NULL) { return VANILLA_WINDOW_ERR_NULL_POINTER; }

    postProcessingInfos = VANILLA_mmap(sizeof(VANILLA_PostProcessingCreateInfo) * count);
    if (postProcessingInfos == VANILLA_MAP_FAILED) {
        postProcessingInfos = NULL;
        return VANILLA_WINDOW_ERR_ALLOC_FAILED;
    }

    memcpy(postProcessingInfos, infos, sizeof(VANILLA_PostProcessingCreateInfo) * count);
    vulkan.postProcessingCount = count;

    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT void VANILLA_enablePostProcessing(void) {
    if (didstart == true) { return; }
    enablePostProcessing = true;
}

VANILLA_EXPORT void VANILLA_disablePostProcessing(void) {
    if (didstart == true) { return; }
    enablePostProcessing = false;
}