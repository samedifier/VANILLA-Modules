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

#ifndef VANILLA_AUDIO_H
#define VANILLA_AUDIO_H

#include "main.h"

int  VANILLA_AUDIO_init(void);
void VANILLA_AUDIO_clean(void);

/* One mixing pass on the module thread. Must block / sleep inside (INDEPENDENT modules are called in a tight
   loop by ANYCORE), but never longer than a few milliseconds so shutdown stays fast. */
void VANILLA_AUDIO_pass(void);

/* Main thread, every frame (injectStream): frees sounds the mixer has let go of. */
void VANILLA_AUDIO_collect(void);

#endif // VANILLA_AUDIO_H
