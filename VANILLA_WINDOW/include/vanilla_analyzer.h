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

#ifndef VANILLA_ANALYZER_H
#define VANILLA_ANALYZER_H

#include "vanilla_window_vulkan.h"
#include "main.h"

void VANILLA_analyzeStream();
void VANILLA_analyzeTransformWorker(uint16_t workerIndex, uint16_t activeWorkers);

#endif // VANILLA_ANALYZER_H