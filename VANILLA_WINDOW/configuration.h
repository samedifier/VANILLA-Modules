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

#ifndef CONFIGURATION_H
#define CONFIGURATION_H

#define OFF 0
#define ON  1

#define GET_PRECISION(id) ((id >> 16) & 0XFF)
#define GET_DIMENSION(id) ((id >> 8)  & 0XFF)
#define GET_VERSION(id)   (id & 0XFF)

#if defined(_WIN32)
    /* Windows: zero-filled pages straight from the OS, like anonymous mmap. Failure = NULL. */
    #define VANILLA_EXPORT __declspec(dllexport)

    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
    #undef near   /* legacy empty macros of windows.h; the code uses these words as names */
    #undef far
    #define VANILLA_mmap(size) VirtualAlloc(NULL, (size), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)
    #define VANILLA_munmap(ptr, size) ((void)(size), VirtualFree((ptr), 0, MEM_RELEASE))
    #define VANILLA_MAP_FAILED NULL
#else
    #define VANILLA_EXPORT __attribute__((visibility("default")))

    #include <sys/mman.h>
    #define VANILLA_mmap(size) mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0)
    #define VANILLA_munmap(ptr, size) munmap(ptr, size)
    #define VANILLA_MAP_FAILED MAP_FAILED
#endif

static inline float VANILLA_minf(float a, float b) {
    return (a < b) ? a : b;
}

#define VANILLA_VERSION_MAJOR 1
#define VANILLA_VERSION_MINOR 2
#define VANILLA_VERSION_PATCH 2
#define VANILLA_VERSION_FLAGS 0

#define VANILLA_VERSION ((uint32_t)((VANILLA_VERSION_MAJOR << 24) | (VANILLA_VERSION_MINOR << 16) | (VANILLA_VERSION_PATCH << 8) | VANILLA_VERSION_FLAGS))

#endif // CONFIGURATION_H
