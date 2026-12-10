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

#ifndef STANDARDCOMPONENT_H
#define STANDARDCOMPONENT_H

#include "primitives.h"

#include <stddef.h>

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
    #undef near
    #undef far
    #define STANDARDCOMPONENT_mmap(size) VirtualAlloc(NULL, (size), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)
    #define STANDARDCOMPONENT_munmap(ptr, size) ((void)(size), VirtualFree((ptr), 0, MEM_RELEASE))
    #define STANDARDCOMPONENT_MAP_FAILED NULL
#else
    #include <sys/mman.h>
    #define STANDARDCOMPONENT_mmap(size) mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0)
    #define STANDARDCOMPONENT_munmap(ptr, size) munmap(ptr, size)
    #define STANDARDCOMPONENT_MAP_FAILED MAP_FAILED
#endif

typedef enum {
    STANDARDCOMPONENT_SUCCESS = 0,
    STANDARDCOMPONENT_ERR_ALREADY_INIT,
    STANDARDCOMPONENT_ERR_NOT_INIT,
    STANDARDCOMPONENT_ERR_INVALID_STANDARDCOMPONENT,
    STANDARDCOMPONENT_ERR_INVALID_ENTITY,
    STANDARDCOMPONENT_ERR_INVALID_DATA_SIZE,
    STANDARDCOMPONENT_ERR_NULL_POINTER,
    STANDARDCOMPONENT_ERR_ALLOC_FAILED,
    STANDARDCOMPONENT_ERR_CHUNK_LIMIT,
    STANDARDCOMPONENT_ERR_NO_CHUNK,
    STANDARDCOMPONENT_ERR_CAPACITY_REACHED,
    STANDARDCOMPONENT_ERR_ALREADY_HAS,
    STANDARDCOMPONENT_ERR_DOESNT_HAVE
} StandardComponent_RESULT;

typedef struct {
    uint32_t* validFlags;
    uint16_t* generations;
    void*     data;
    uint32_t  count;
} StandardComponent_Chunk;

typedef struct {
    StandardComponent_Chunk* chunks;

    uint32_t chunkCount;
    uint32_t chunkLimit;

    uint32_t totalCount;
    size_t   dataSize;

    bool didinit;
} StandardComponent;

#endif // STANDARDCOMPONENT_H
