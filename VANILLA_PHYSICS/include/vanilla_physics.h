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

#ifndef VANILLA_PHYSICS_H
#define VANILLA_PHYSICS_H

#include "main.h"

int  VANILLA_PHYSICS_init(void);
void VANILLA_PHYSICS_clean(void);

/* Module thread: advances the accumulator by the stream's elapsed time and runs the due fixed steps. */
void VANILLA_PHYSICS_tick(double elapsed);

#endif // VANILLA_PHYSICS_H
