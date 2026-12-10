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
 * GPU debris: cosmetic bodies (rubble, chips, sparks) simulated and drawn on the GPU, never read back.
 *
 * Slots: debrisLimit transforms + material slots ABOVE the entity range (transform / material slot buffers are
 * sized entityCapacity + debrisLimit). ANYCORE's transform upload only reaches the highest entity index, so it
 * never touches them. A debris kind (createDebrisKind) owns a contiguous run of slots used as a ring; it draws
 * like its template entity (model, material, pipeline, alpha list) with one vkCmdDrawIndexed per kind and list,
 * firstInstance = its first slot: the scene and shadow shaders read transforms[gl_InstanceIndex] and
 * materialSlots[gl_InstanceIndex] as for any entity, so debris are lit, shadowed and captured unchanged.
 *
 * Each frame (recordDebris, after skinning): pending spawns (built on the CPU) are written into the particle
 * buffer, the kinds / colliders are updated when they changed, and debris.comp integrates every used slot over
 * the time given by stepDebris since the last frame (0 = frozen) and writes its transform. Colliders: up to
 * VANILLA_DEBRIS_COLLIDER_LIMIT spheres / boxes / capsules given by setDebrisColliders (a game passes its
 * physics bodies) and the static world, a signed distance grid baked on the CPU by setDebrisWorld (binding 4).
 * Debris do not collide with each other and push nothing.
 *
 * Culling: a kind's slots are 256-slot chunks (kinds start on a chunk). debris.comp gathers each chunk's box of
 * live debris (model sphere x scale around each); every cull pass (VANILLA_VK_cullPassEx: main camera, shadow
 * views, captures) runs debriscull.comp, which writes the chunks' draw commands with the invisible ones at 0
 * instances; a kind draws its chunks with one vkCmdDrawIndexedIndirect. Without culling: the template commands.
 *
 * The template must stay alive while its kind exists (destroy the kind first).
 */

#include "vanilla_window_vulkan_utils.h"
#include "vanilla_window_debris_spv.h"
#include "vanilla_window_debris_sdf.h"
#include "vanilla_platform.h"
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>

uint32_t        debrisLimit         = 32768;   /* slots (x 64 B transform + 16 B material slot + 64 B state) */
static bool     didsetdebrislimit   = false;
static bool     debrisActive        = false;
static uint32_t debrisTransformBase = 0;       /* = entity capacity */

#define VANILLA_DEBRIS_KIND_LIMIT     64
#define VANILLA_DEBRIS_CHUNK          256      /* slots a culled draw (4 debris.comp groups) */
#define VANILLA_DEBRIS_SPAWN_LIMIT    8192     /* new debris per frame (more are dropped) */
#define VANILLA_DEBRIS_MAX_SUBSTEP    (1.0f / 120.0f)
#define VANILLA_DEBRIS_MAX_STEPS      4

typedef struct { float posLife[4]; float velKind[4]; float rot[4]; float spinFlags[4]; } VANILLA_GPUDebris;
typedef struct { float scaleRadius[4]; float material[4]; float cull[4]; } VANILLA_GPUDebrisKind;
typedef struct { float posType[4]; float rot[4]; float size[4]; float vel[4]; } VANILLA_GPUDebrisCollider;
typedef struct {
    float gravityDt[4];
    uint32_t count, transformBase, colliderCount, substeps;
    float sdfOrigin[4];    /* xyz, w voxel */
    uint32_t sdfDims[4];   /* xyz, w 1 = baked */
    uint32_t maxOffset;    /* chunk maxima start (uints) */
} VANILLA_DebrisPush;

typedef struct { float planes[6][4]; uint32_t chunkCount, maxOffset; } VANILLA_DebrisCullPush;

typedef struct {
    bool     alive;
    uint16_t generation;
    uint32_t templateSlot;
    uint32_t base, capacity;
    uint32_t reserved;       /* capacity rounded up to whole chunks */
    uint32_t head;           /* next ring slot */
    uint32_t used;           /* slots ever written (<= capacity): instances drawn */
    float    lifetime;
    VANILLA_GPUMaterialSlot material;   /* last copy written to its slots (the template's, drawable) */
    bool     materialWritten;
} VANILLA_DebrisKindState;

static VANILLA_DebrisKindState kinds[VANILLA_DEBRIS_KIND_LIMIT];
static VANILLA_GPUDebrisKind   kindsHost[VANILLA_DEBRIS_KIND_LIMIT];
static bool                    kindsDirty = false;

static VANILLA_GPUDebrisCollider colliderHost[VANILLA_DEBRIS_COLLIDER_LIMIT];
static uint32_t                  colliderCount = 0;
static bool                      collidersDirty = false;

static VANILLA_GPUDebris* spawnHost = NULL;     /* VANILLA_DEBRIS_SPAWN_LIMIT */
static uint32_t*          spawnSlot = NULL;
static uint32_t           spawnCount = 0;

static float    pendingTime = 0.0f;
static float    gravity[3] = { 0.0f, -9.81f, 0.0f };
static uint32_t highWater = 0;   /* slots below it are updated */
static uint32_t rngState = 0x9E3779B9u;

static VkBuffer       particleBuffer = VK_NULL_HANDLE;  static VkDeviceMemory particleMemory = VK_NULL_HANDLE;
static VkBuffer       kindBuffer     = VK_NULL_HANDLE;  static VkDeviceMemory kindMemory     = VK_NULL_HANDLE;
static VkBuffer       colliderBuffer = VK_NULL_HANDLE;  static VkDeviceMemory colliderMemory = VK_NULL_HANDLE;
static VkBuffer       sdfBuffer      = VK_NULL_HANDLE;  static VkDeviceMemory sdfMemory      = VK_NULL_HANDLE;
static float          sdfOrigin[4];
static uint32_t       sdfDims[4];
#define VANILLA_DEBRIS_SDF_BYTES (32ull << 20)   /* the world grid's budget (int16 a voxel) */
#define VANILLA_DEBRIS_BINDINGS  6

static uint32_t       chunkCount = 0;
static VkBuffer       boundsBuffer   = VK_NULL_HANDLE;  static VkDeviceMemory boundsMemory   = VK_NULL_HANDLE;
static VkBuffer       templateBuffer = VK_NULL_HANDLE;  static VkDeviceMemory templateMemory = VK_NULL_HANDLE;
static VkBuffer       outputBuffer   = VK_NULL_HANDLE;  static VkDeviceMemory outputMemory   = VK_NULL_HANDLE;
static VkDrawIndexedIndirectCommand* templateHost = NULL;
static VkDescriptorSetLayout cullSetLayout = VK_NULL_HANDLE;
static VkDescriptorPool      cullPool      = VK_NULL_HANDLE;
static VkDescriptorSet       cullSet       = VK_NULL_HANDLE;
static VkPipelineLayout      cullLayout    = VK_NULL_HANDLE;
static VkPipeline            cullPipeline  = VK_NULL_HANDLE;
static bool                  culledThisPass = false;   /* outputBuffer holds the last cull pass's commands */
static VkDescriptorSetLayout debrisSetLayout = VK_NULL_HANDLE;
static VkDescriptorPool      debrisPool      = VK_NULL_HANDLE;
static VkDescriptorSet       debrisSet       = VK_NULL_HANDLE;
static VkPipelineLayout      debrisLayout    = VK_NULL_HANDLE;
static VkPipeline            debrisPipeline  = VK_NULL_HANDLE;

/* --------------------------------------------------------- */
/* Helpers                                                    */
/* --------------------------------------------------------- */

static float rnd(void) {   /* xorshift32, [0, 1) */
    rngState ^= rngState << 13;
    rngState ^= rngState >> 17;
    rngState ^= rngState << 5;
    return (float)(rngState >> 8) * (1.0f / 16777216.0f);
}

/* A uniform point in the unit ball. */
static void rndBall(float out[3]) {
    for (;;) {
        const float x = rnd() * 2.0f - 1.0f, y = rnd() * 2.0f - 1.0f, z = rnd() * 2.0f - 1.0f;
        if (x * x + y * y + z * z <= 1.0f) { out[0] = x; out[1] = y; out[2] = z; return; }
    }
}

static int debrisBuffer(VkDeviceSize size, VkBuffer* outBuffer, VkDeviceMemory* outMemory) {
    VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    if (vkCreateBuffer(vulkan.device, &info, NULL, outBuffer) != VK_SUCCESS) { *outBuffer = VK_NULL_HANDLE; return 1; }
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(vulkan.device, *outBuffer, &requirements);
    *outMemory = VANILLA_gmmap(&requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (*outMemory == VK_NULL_HANDLE) { return 1; }
    if (vkBindBufferMemory(vulkan.device, *outBuffer, *outMemory, 0) != VK_SUCCESS) { return 1; }
    return 0;
}

static void debrisBufferDestroy(VkBuffer* buffer, VkDeviceMemory* memory) {
    if (*buffer != VK_NULL_HANDLE) { vkDestroyBuffer(vulkan.device, *buffer, NULL); *buffer = VK_NULL_HANDLE; }
    if (*memory != VK_NULL_HANDLE) { VANILLA_gmunmap(*memory); *memory = VK_NULL_HANDLE; }
}

static void debrisBarrier(VkCommandBuffer commandBuffer, VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                          VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
    VkMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = srcStage, .srcAccessMask = srcAccess,
        .dstStageMask = dstStage, .dstAccessMask = dstAccess
    };
    VkDependencyInfo dependencyInfo = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &barrier };
    vkCmdPipelineBarrier2(commandBuffer, &dependencyInfo);
}

/* vkCmdUpdateBuffer takes at most 65536 bytes per call. */
static void debrisUpdate(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, const void* data, VkDeviceSize size) {
    const uint8_t* bytes = (const uint8_t*)data;
    VkDeviceSize done = 0;
    while (done < size) {
        VkDeviceSize chunk = size - done;
        if (chunk > 65536) { chunk = 65536; }
        vkCmdUpdateBuffer(commandBuffer, buffer, offset + done, chunk, bytes + done);
        done += chunk;
    }
}

static VANILLA_DebrisKindState* getKind(DebrisKindID id) {
    if (!debrisActive || id.slot >= VANILLA_DEBRIS_KIND_LIMIT) { return NULL; }
    VANILLA_DebrisKindState* k = &kinds[id.slot];
    return (k->alive && k->generation == id.generation) ? k : NULL;
}

/* First free run of `count` slots (whole chunks) between the live kinds. */
static uint32_t allocSlots(uint32_t count) {
    uint32_t start = 0;
    for (;;) {
        bool moved = false;
        for (uint32_t i = 0; i < VANILLA_DEBRIS_KIND_LIMIT; i++) {
            const VANILLA_DebrisKindState* k = &kinds[i];
            if (!k->alive) { continue; }
            if (start < k->base + k->reserved && k->base < start + count) { start = k->base + k->reserved; moved = true; }
        }
        if (!moved) { break; }
    }
    return ((uint64_t)start + count <= debrisLimit) ? start : UINT32_MAX;
}

static void updateHighWater(void) {
    highWater = 0;
    for (uint32_t i = 0; i < VANILLA_DEBRIS_KIND_LIMIT; i++) {
        if (kinds[i].alive && kinds[i].base + kinds[i].reserved > highWater) { highWater = kinds[i].base + kinds[i].reserved; }
    }
}

/* The template's model, if it is alive and uploaded. */
static bool templateModel(const VANILLA_DebrisKindState* k, const ModelLookup** outModel) {
    const uint32_t slot = k->templateSlot;
    const uint32_t chunk = slot >> CHUNKSHIFT, local = slot & CHUNKMASK;
    if (stream == NULL || chunk >= stream->chunkCount) { return false; }
    if ((stream->sceneChunks[chunk].validFlags[local >> 5] & (1u << (local & 31))) == 0) { return false; }
    const ModelLookup* lookup = vulkan.mappedModelLookupPtr != NULL ? (const ModelLookup*)vulkan.mappedModelLookupPtr
                                                                    : (const ModelLookup*)vulkan.mappedUploadModelLookupPtr;
    if (lookup == NULL || vulkan.vramModelList == NULL) { return false; }
    const uint32_t model = vulkan.vramModelList[slot];
    if (model == UINT32_MAX || !lookup[model].inuse || lookup[model].indexCount == 0) { return false; }
    *outModel = &lookup[model];
    return true;
}

/* --------------------------------------------------------- */
/* Pipeline                                                   */
/* --------------------------------------------------------- */

static int createDebrisPipeline(void) {
    VkDescriptorSetLayoutBinding bindings[VANILLA_DEBRIS_BINDINGS];
    for (uint32_t i = 0; i < VANILLA_DEBRIS_BINDINGS; i++) {
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT
        };
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = VANILLA_DEBRIS_BINDINGS, .pBindings = bindings };
    if (vkCreateDescriptorSetLayout(vulkan.device, &layoutInfo, NULL, &debrisSetLayout) != VK_SUCCESS) { debrisSetLayout = VK_NULL_HANDLE; return 1; }

    VkDescriptorPoolSize poolSize = { .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = VANILLA_DEBRIS_BINDINGS };
    VkDescriptorPoolCreateInfo poolInfo = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &poolSize };
    if (vkCreateDescriptorPool(vulkan.device, &poolInfo, NULL, &debrisPool) != VK_SUCCESS) { debrisPool = VK_NULL_HANDLE; return 1; }

    VkDescriptorSetAllocateInfo allocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = debrisPool, .descriptorSetCount = 1, .pSetLayouts = &debrisSetLayout
    };
    if (vkAllocateDescriptorSets(vulkan.device, &allocInfo, &debrisSet) != VK_SUCCESS) { return 1; }

    const VkDescriptorBufferInfo infos[VANILLA_DEBRIS_BINDINGS] = {
        { vulkan.globalTransformBuffer, 0, VK_WHOLE_SIZE },
        { particleBuffer,               0, VK_WHOLE_SIZE },
        { kindBuffer,                   0, VK_WHOLE_SIZE },
        { colliderBuffer,               0, VK_WHOLE_SIZE },
        { sdfBuffer,                    0, VK_WHOLE_SIZE },
        { boundsBuffer,                 0, VK_WHOLE_SIZE }
    };
    VkWriteDescriptorSet writes[VANILLA_DEBRIS_BINDINGS];
    for (uint32_t i = 0; i < VANILLA_DEBRIS_BINDINGS; i++) {
        writes[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = debrisSet, .dstBinding = i, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[i]
        };
    }
    vkUpdateDescriptorSets(vulkan.device, VANILLA_DEBRIS_BINDINGS, writes, 0, NULL);

    const VkPushConstantRange range = { .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0, .size = sizeof(VANILLA_DebrisPush) };
    VkPipelineLayoutCreateInfo pipelineLayoutInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &debrisSetLayout,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &range
    };
    if (vkCreatePipelineLayout(vulkan.device, &pipelineLayoutInfo, NULL, &debrisLayout) != VK_SUCCESS) { debrisLayout = VK_NULL_HANDLE; return 1; }

    VkShaderModuleCreateInfo shaderInfo = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = VANILLA_debrisSpv_len * sizeof(uint32_t), .pCode = VANILLA_debrisSpv
    };
    VkShaderModule shaderModule = VK_NULL_HANDLE;
    if (vkCreateShaderModule(vulkan.device, &shaderInfo, NULL, &shaderModule) != VK_SUCCESS) { return 1; }

    VkComputePipelineCreateInfo pipelineInfo = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shaderModule, .pName = "main" },
        .layout = debrisLayout,
        .basePipelineIndex = -1
    };
    const VkResult result = vkCreateComputePipelines(vulkan.device, VK_NULL_HANDLE, 1, &pipelineInfo, NULL, &debrisPipeline);
    vkDestroyShaderModule(vulkan.device, shaderModule, NULL);
    if (result != VK_SUCCESS) { debrisPipeline = VK_NULL_HANDLE; return 1; }
    return 0;
}

static int createCullPipeline(void) {
    VkDescriptorSetLayoutBinding bindings[3];
    for (uint32_t i = 0; i < 3; i++) {
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT
        };
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = bindings };
    if (vkCreateDescriptorSetLayout(vulkan.device, &layoutInfo, NULL, &cullSetLayout) != VK_SUCCESS) { cullSetLayout = VK_NULL_HANDLE; return 1; }
    VkDescriptorPoolSize poolSize = { .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 3 };
    VkDescriptorPoolCreateInfo poolInfo = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &poolSize };
    if (vkCreateDescriptorPool(vulkan.device, &poolInfo, NULL, &cullPool) != VK_SUCCESS) { cullPool = VK_NULL_HANDLE; return 1; }
    VkDescriptorSetAllocateInfo allocInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = cullPool, .descriptorSetCount = 1, .pSetLayouts = &cullSetLayout
    };
    if (vkAllocateDescriptorSets(vulkan.device, &allocInfo, &cullSet) != VK_SUCCESS) { return 1; }
    const VkDescriptorBufferInfo infos[3] = { { boundsBuffer, 0, VK_WHOLE_SIZE }, { templateBuffer, 0, VK_WHOLE_SIZE }, { outputBuffer, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet writes[3];
    for (uint32_t i = 0; i < 3; i++) {
        writes[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = cullSet, .dstBinding = i, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[i]
        };
    }
    vkUpdateDescriptorSets(vulkan.device, 3, writes, 0, NULL);

    const VkPushConstantRange range = { .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0, .size = sizeof(VANILLA_DebrisCullPush) };
    VkPipelineLayoutCreateInfo pipelineLayoutInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &cullSetLayout,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &range
    };
    if (vkCreatePipelineLayout(vulkan.device, &pipelineLayoutInfo, NULL, &cullLayout) != VK_SUCCESS) { cullLayout = VK_NULL_HANDLE; return 1; }
    VkShaderModuleCreateInfo shaderInfo = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = VANILLA_debrisCullSpv_len * sizeof(uint32_t), .pCode = VANILLA_debrisCullSpv
    };
    VkShaderModule shaderModule = VK_NULL_HANDLE;
    if (vkCreateShaderModule(vulkan.device, &shaderInfo, NULL, &shaderModule) != VK_SUCCESS) { return 1; }
    VkComputePipelineCreateInfo pipelineInfo = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shaderModule, .pName = "main" },
        .layout = cullLayout,
        .basePipelineIndex = -1
    };
    const VkResult result = vkCreateComputePipelines(vulkan.device, VK_NULL_HANDLE, 1, &pipelineInfo, NULL, &cullPipeline);
    vkDestroyShaderModule(vulkan.device, shaderModule, NULL);
    if (result != VK_SUCCESS) { cullPipeline = VK_NULL_HANDLE; return 1; }
    return 0;
}

/* --------------------------------------------------------- */
/* Init / destroy                                             */
/* --------------------------------------------------------- */

int VANILLA_VK_initDebris(void) {
    debrisActive = false;
    debrisTransformBase = stream->chunkLimit * CHUNKSIZE;
    if (debrisLimit == 0) { return 0; }

    memset(kinds, 0, sizeof(kinds));
    memset(kindsHost, 0, sizeof(kindsHost));
    colliderCount = spawnCount = highWater = 0;
    pendingTime = 0.0f;

    spawnHost = VANILLA_mmap(sizeof(VANILLA_GPUDebris) * VANILLA_DEBRIS_SPAWN_LIMIT);
    spawnSlot = VANILLA_mmap(sizeof(uint32_t) * VANILLA_DEBRIS_SPAWN_LIMIT);
    if (spawnHost == VANILLA_MAP_FAILED || spawnSlot == VANILLA_MAP_FAILED) { goto fail; }

    if (debrisBuffer((VkDeviceSize)debrisLimit * sizeof(VANILLA_GPUDebris), &particleBuffer, &particleMemory)) { goto fail; }
    if (debrisBuffer(sizeof(kindsHost), &kindBuffer, &kindMemory)) { goto fail; }
    if (debrisBuffer(sizeof(colliderHost), &colliderBuffer, &colliderMemory)) { goto fail; }
    if (debrisBuffer(16, &sdfBuffer, &sdfMemory)) { goto fail; }   /* no world yet (sdfDims[3] = 0) */
    chunkCount = (debrisLimit + VANILLA_DEBRIS_CHUNK - 1) / VANILLA_DEBRIS_CHUNK;
    templateHost = VANILLA_mmap(sizeof(VkDrawIndexedIndirectCommand) * chunkCount);
    if (templateHost == VANILLA_MAP_FAILED) { templateHost = NULL; goto fail; }
    memset(templateHost, 0, sizeof(VkDrawIndexedIndirectCommand) * chunkCount);
    if (debrisBuffer((VkDeviceSize)chunkCount * 6 * sizeof(uint32_t), &boundsBuffer, &boundsMemory)) { goto fail; }
    if (debrisBuffer((VkDeviceSize)chunkCount * sizeof(VkDrawIndexedIndirectCommand), &templateBuffer, &templateMemory)) { goto fail; }
    if (debrisBuffer((VkDeviceSize)chunkCount * sizeof(VkDrawIndexedIndirectCommand), &outputBuffer, &outputMemory)) { goto fail; }
    if (createCullPipeline()) { goto fail; }
    memset(sdfOrigin, 0, sizeof(sdfOrigin));
    memset(sdfDims, 0, sizeof(sdfDims));
    if (createDebrisPipeline()) { goto fail; }

    /* Slots start dead (life 0) with their zero matrix still to write: one clear. */
    VkCommandBuffer commandBuffer = VANILLA_VK_beginSingleTimeCommands();
    if (commandBuffer == VK_NULL_HANDLE) { goto fail; }
    vkCmdFillBuffer(commandBuffer, particleBuffer, 0, VK_WHOLE_SIZE, 0);
    vkCmdFillBuffer(commandBuffer, templateBuffer, 0, VK_WHOLE_SIZE, 0);
    vkCmdFillBuffer(commandBuffer, outputBuffer, 0, VK_WHOLE_SIZE, 0);
    vkCmdFillBuffer(commandBuffer, vulkan.globalTransformBuffer, (VkDeviceSize)debrisTransformBase * sizeof(mat4),
                    (VkDeviceSize)debrisLimit * sizeof(mat4), 0);
    if (VANILLA_VK_endSingleTimeCommands(commandBuffer)) { goto fail; }

    debrisActive = true;
    return 0;

fail:
    printf("[VANILLA WINDOW] debris init failed\n");
    VANILLA_VK_destroyDebris();
    return 1;
}

void VANILLA_VK_destroyDebris(void) {
    if (cullPipeline != VK_NULL_HANDLE) { vkDestroyPipeline(vulkan.device, cullPipeline, NULL); cullPipeline = VK_NULL_HANDLE; }
    if (cullLayout != VK_NULL_HANDLE) { vkDestroyPipelineLayout(vulkan.device, cullLayout, NULL); cullLayout = VK_NULL_HANDLE; }
    if (cullPool != VK_NULL_HANDLE) { vkDestroyDescriptorPool(vulkan.device, cullPool, NULL); cullPool = VK_NULL_HANDLE; cullSet = VK_NULL_HANDLE; }
    if (cullSetLayout != VK_NULL_HANDLE) { vkDestroyDescriptorSetLayout(vulkan.device, cullSetLayout, NULL); cullSetLayout = VK_NULL_HANDLE; }
    debrisBufferDestroy(&boundsBuffer, &boundsMemory);
    debrisBufferDestroy(&templateBuffer, &templateMemory);
    debrisBufferDestroy(&outputBuffer, &outputMemory);
    if (templateHost != NULL) { VANILLA_munmap(templateHost, sizeof(VkDrawIndexedIndirectCommand) * chunkCount); templateHost = NULL; }
    if (debrisPipeline != VK_NULL_HANDLE) { vkDestroyPipeline(vulkan.device, debrisPipeline, NULL); debrisPipeline = VK_NULL_HANDLE; }
    if (debrisLayout != VK_NULL_HANDLE) { vkDestroyPipelineLayout(vulkan.device, debrisLayout, NULL); debrisLayout = VK_NULL_HANDLE; }
    if (debrisPool != VK_NULL_HANDLE) { vkDestroyDescriptorPool(vulkan.device, debrisPool, NULL); debrisPool = VK_NULL_HANDLE; debrisSet = VK_NULL_HANDLE; }
    if (debrisSetLayout != VK_NULL_HANDLE) { vkDestroyDescriptorSetLayout(vulkan.device, debrisSetLayout, NULL); debrisSetLayout = VK_NULL_HANDLE; }
    debrisBufferDestroy(&particleBuffer, &particleMemory);
    debrisBufferDestroy(&kindBuffer, &kindMemory);
    debrisBufferDestroy(&colliderBuffer, &colliderMemory);
    debrisBufferDestroy(&sdfBuffer, &sdfMemory);
    if (spawnHost != NULL && (void*)spawnHost != VANILLA_MAP_FAILED) { VANILLA_munmap(spawnHost, sizeof(VANILLA_GPUDebris) * VANILLA_DEBRIS_SPAWN_LIMIT); }
    if (spawnSlot != NULL && (void*)spawnSlot != VANILLA_MAP_FAILED) { VANILLA_munmap(spawnSlot, sizeof(uint32_t) * VANILLA_DEBRIS_SPAWN_LIMIT); }
    spawnHost = NULL;
    spawnSlot = NULL;
    debrisActive = false;
}

/* --------------------------------------------------------- */
/* Per frame                                                  */
/* --------------------------------------------------------- */

/* Kinds copy their template's material slot (drawable, its own NO_CAST_SHADOW kept) when it changed. */
static void refreshMaterials(void) {
    const VANILLA_GPUMaterialSlot* slots = (const VANILLA_GPUMaterialSlot*)vulkan.mappedMaterialSlotBufferPtr;
    VANILLA_GPUMaterialSlot* tail = (VANILLA_GPUMaterialSlot*)vulkan.mappedMaterialSlotBufferPtr + debrisTransformBase;
    for (uint32_t i = 0; i < VANILLA_DEBRIS_KIND_LIMIT; i++) {
        VANILLA_DebrisKindState* k = &kinds[i];
        if (!k->alive) { continue; }
        VANILLA_GPUMaterialSlot m = slots[k->templateSlot];
        m.flags1 &= ~VANILLA_ENTITYFLAGS1_NO_RENDER;   /* a hidden template still draws its debris */
        if (k->materialWritten && memcmp(&m, &k->material, sizeof(m)) == 0) { continue; }
        for (uint32_t s = 0; s < k->capacity; s++) { tail[k->base + s] = m; }
        VANILLA_VK_markMaterialSlotsDirty(debrisTransformBase + k->base, k->capacity);
        k->material = m;
        k->materialWritten = true;
    }
}

/* Each kind's drawn radius (its model's sphere x scale, around the debris position) and its chunks' commands. */
static uint32_t refreshDraws(void) {
    uint32_t usedChunks = 0;
    for (uint32_t i = 0; i < VANILLA_DEBRIS_KIND_LIMIT; i++) {
        VANILLA_DebrisKindState* k = &kinds[i];
        if (!k->alive) { continue; }
        const ModelLookup* model;
        const bool ready = templateModel(k, &model);
        const uint32_t first = k->base / VANILLA_DEBRIS_CHUNK, chunks = k->reserved / VANILLA_DEBRIS_CHUNK;
        for (uint32_t c = 0; c < chunks; c++) {
            const uint32_t start = c * VANILLA_DEBRIS_CHUNK;
            const uint32_t n = k->used > start ? (k->used - start < VANILLA_DEBRIS_CHUNK ? k->used - start : VANILLA_DEBRIS_CHUNK) : 0u;
            templateHost[first + c] = (VkDrawIndexedIndirectCommand){
                ready ? model->indexCount : 0u, ready && k->materialWritten ? n : 0u, ready ? model->firstIndex : 0u,
                ready ? (int32_t)model->firstVertex : 0, debrisTransformBase + k->base + start
            };
        }
        if (first + chunks > usedChunks) { usedChunks = first + chunks; }

        if (!ready) { continue; }
        float sphere[4];
        float radius = 1e6f;
        const float* sc = kindsHost[i].scaleRadius;
        if (VANILLA_VK_cullModelSphere(vulkan.vramModelList[k->templateSlot], sphere)) {
            const float cx = sphere[0] * sc[0], cy = sphere[1] * sc[1], cz = sphere[2] * sc[2];
            const float ms = fmaxf(fabsf(sc[0]), fmaxf(fabsf(sc[1]), fabsf(sc[2])));
            radius = sqrtf(cx * cx + cy * cy + cz * cz) + sphere[3] * ms;
        }
        if (kindsHost[i].cull[0] != radius) { kindsHost[i].cull[0] = radius; kindsDirty = true; }
    }
    return usedChunks;
}

void VANILLA_VK_recordDebris(VkCommandBuffer commandBuffer) {
    if (!debrisActive || highWater == 0) { spawnCount = 0; return; }
    refreshMaterials();
    const uint32_t usedChunks = refreshDraws();

    const VkPipelineStageFlags2 cs = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    const VkPipelineStageFlags2 vs = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
    const VkPipelineStageFlags2 indirect = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;

    {   /* last frame's compute / indirect reads and writes before the new data */
        debrisBarrier(commandBuffer, cs | indirect, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        if (usedChunks > 0) { debrisUpdate(commandBuffer, templateBuffer, 0, templateHost, (VkDeviceSize)usedChunks * sizeof(VkDrawIndexedIndirectCommand)); }
        vkCmdFillBuffer(commandBuffer, boundsBuffer, 0, (VkDeviceSize)chunkCount * 3 * sizeof(uint32_t), 0xFFFFFFFFu);   /* minima: empty */
        vkCmdFillBuffer(commandBuffer, boundsBuffer, (VkDeviceSize)chunkCount * 3 * sizeof(uint32_t), (VkDeviceSize)chunkCount * 3 * sizeof(uint32_t), 0u);
        if (kindsDirty) { debrisUpdate(commandBuffer, kindBuffer, 0, kindsHost, sizeof(kindsHost)); kindsDirty = false; }
        if (collidersDirty && colliderCount > 0) {
            debrisUpdate(commandBuffer, colliderBuffer, 0, colliderHost, sizeof(VANILLA_GPUDebrisCollider) * colliderCount);
        }
        collidersDirty = false;
        for (uint32_t i = 0; i < spawnCount;) {   /* consecutive slots go up together */
            uint32_t run = 1;
            while (i + run < spawnCount && spawnSlot[i + run] == spawnSlot[i] + run) { run++; }
            debrisUpdate(commandBuffer, particleBuffer, (VkDeviceSize)spawnSlot[i] * sizeof(VANILLA_GPUDebris),
                         &spawnHost[i], (VkDeviceSize)run * sizeof(VANILLA_GPUDebris));
            i += run;
        }
        spawnCount = 0;
    }

    /* Simulation time since the last frame, in equal substeps; nothing to do when frozen (transforms kept). */
    float dt = pendingTime;
    pendingTime = 0.0f;
    if (dt > VANILLA_DEBRIS_MAX_SUBSTEP * VANILLA_DEBRIS_MAX_STEPS) { dt = VANILLA_DEBRIS_MAX_SUBSTEP * VANILLA_DEBRIS_MAX_STEPS; }
    uint32_t substeps = (uint32_t)ceilf(dt / VANILLA_DEBRIS_MAX_SUBSTEP);
    if (substeps == 0) { substeps = 1; }   /* still runs: new debris get their transforms */

    debrisBarrier(commandBuffer,
                  VK_PIPELINE_STAGE_2_TRANSFER_BIT | vs, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                  cs, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

    const VANILLA_DebrisPush push = {
        { gravity[0], gravity[1], gravity[2], dt / (float)substeps },
        highWater, debrisTransformBase, colliderCount, substeps,
        { sdfOrigin[0], sdfOrigin[1], sdfOrigin[2], sdfOrigin[3] },
        { sdfDims[0], sdfDims[1], sdfDims[2], sdfDims[3] },
        chunkCount * 3
    };
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, debrisPipeline);
    vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, debrisLayout, 0, 1, &debrisSet, 0, NULL);
    vkCmdPushConstants(commandBuffer, debrisLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(commandBuffer, (highWater + 63) / 64, 1, 1);

    /* transforms -> vertex shaders, chunk boxes -> cull passes, template commands -> unculled indirect draws */
    debrisBarrier(commandBuffer, cs | VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                  vs | cs | indirect, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
}

/* Inside VANILLA_VK_cullPassEx (between its barriers): the chunks against this pass's frustum. */
void VANILLA_VK_debrisCull(VkCommandBuffer commandBuffer, const float planes[6][4]) {
    culledThisPass = false;
    if (!debrisActive || highWater == 0 || cullPipeline == VK_NULL_HANDLE) { return; }
    VANILLA_DebrisCullPush push;
    memcpy(push.planes, planes, sizeof(push.planes));
    push.chunkCount = (highWater + VANILLA_DEBRIS_CHUNK - 1) / VANILLA_DEBRIS_CHUNK;
    push.maxOffset = chunkCount * 3;
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, cullPipeline);
    vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, cullLayout, 0, 1, &cullSet, 0, NULL);
    vkCmdPushConstants(commandBuffer, cullLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(commandBuffer, (push.chunkCount + 63) / 64, 1, 1);
    culledThisPass = true;
}

void VANILLA_VK_debrisCullReset(void) { culledThisPass = false; }

bool VANILLA_VK_debrisDraws(uint16_t pipeline, uint32_t mode) {
    if (!debrisActive || highWater == 0) { return false; }
    for (uint32_t i = 0; i < VANILLA_DEBRIS_KIND_LIMIT; i++) {
        const VANILLA_DebrisKindState* k = &kinds[i];
        if (!k->alive || k->used == 0) { continue; }
        if (vulkan.entityPipelineIndices[k->templateSlot] != pipeline || VANILLA_VK_indirectAlphaMode(k->templateSlot) != mode) { continue; }
        return true;
    }
    return false;
}

/* After the entity list of (pipeline, mode): every kind drawn like its template, its chunks culled by the last cull
   pass (or all of them). Pipeline + scene state bound. */
void VANILLA_VK_drawDebris(VkCommandBuffer commandBuffer, uint16_t pipeline, uint32_t mode) {
    if (!debrisActive || highWater == 0) { return; }
    for (uint32_t i = 0; i < VANILLA_DEBRIS_KIND_LIMIT; i++) {
        const VANILLA_DebrisKindState* k = &kinds[i];
        if (!k->alive || k->used == 0 || !k->materialWritten) { continue; }
        if (vulkan.entityPipelineIndices[k->templateSlot] != pipeline || VANILLA_VK_indirectAlphaMode(k->templateSlot) != mode) { continue; }
        const uint32_t chunks = (k->used + VANILLA_DEBRIS_CHUNK - 1) / VANILLA_DEBRIS_CHUNK;
        vkCmdDrawIndexedIndirect(commandBuffer, culledThisPass ? outputBuffer : templateBuffer,
                                 (VkDeviceSize)(k->base / VANILLA_DEBRIS_CHUNK) * sizeof(VkDrawIndexedIndirectCommand), chunks,
                                 sizeof(VkDrawIndexedIndirectCommand));
    }
}

/* --------------------------------------------------------- */
/* API                                                        */
/* --------------------------------------------------------- */

VANILLA_EXPORT void VANILLA_setDebrisLimit(uint32_t slots) {
    if (didstart || didsetdebrislimit) { return; }
    debrisLimit = slots > (1u << 24) ? (1u << 24) : (slots + VANILLA_DEBRIS_CHUNK - 1) / VANILLA_DEBRIS_CHUNK * VANILLA_DEBRIS_CHUNK;
    didsetdebrislimit = true;
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_createDebrisKind(EntityID templateEntity, const VANILLA_DebrisKindInfo* info, DebrisKindID* outKind) {
    if (didstart == false) { return VANILLA_WINDOW_ERR_DIDNT_START; }
    if (info == NULL || outKind == NULL) { return VANILLA_WINDOW_ERR_NULL_POINTER; }
    if (!debrisActive || templateEntity.slot >= debrisTransformBase || info->capacity == 0 ||
        !(info->radius > 0.0f) || !(info->lifetime > 0.0f)) { return VANILLA_WINDOW_ERR_INVALID_ARGUMENT; }

    uint32_t index = UINT32_MAX;
    for (uint32_t i = 0; i < VANILLA_DEBRIS_KIND_LIMIT; i++) { if (!kinds[i].alive) { index = i; break; } }
    if (index == UINT32_MAX) { return VANILLA_WINDOW_ERR_CAPACITY_REACHED; }
    const uint32_t reserved = (uint32_t)(((uint64_t)info->capacity + VANILLA_DEBRIS_CHUNK - 1) / VANILLA_DEBRIS_CHUNK * VANILLA_DEBRIS_CHUNK);
    const uint32_t base = info->capacity <= debrisLimit ? allocSlots(reserved) : UINT32_MAX;
    if (base == UINT32_MAX) { return VANILLA_WINDOW_ERR_CAPACITY_REACHED; }

    VANILLA_DebrisKindState* k = &kinds[index];
    const uint16_t generation = (uint16_t)(k->generation + 1 != 0 ? k->generation + 1 : 1);
    memset(k, 0, sizeof(*k));
    k->alive = true;
    k->generation = generation;
    k->templateSlot = templateEntity.slot;
    k->base = base;
    k->capacity = info->capacity;
    k->reserved = reserved;
    k->lifetime = info->lifetime;

    VANILLA_GPUDebrisKind* g = &kindsHost[index];
    for (int a = 0; a < 3; a++) { g->scaleRadius[a] = info->scale[a] != 0.0f ? info->scale[a] : 1.0f; }
    g->scaleRadius[3] = info->radius;
    g->material[0] = info->bounce < 0.0f ? 0.0f : (info->bounce > 1.0f ? 1.0f : info->bounce);
    g->material[1] = info->friction < 0.0f ? 0.0f : info->friction;
    g->material[2] = info->drag < 0.0f ? 0.0f : info->drag;
    g->material[3] = info->angularDrag < 0.0f ? 0.0f : info->angularDrag;
    g->cull[0] = 1e6f;   /* until its model's sphere is known: never culled */
    kindsDirty = true;
    updateHighWater();

    outKind->slot = index;
    outKind->generation = generation;
    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_destroyDebrisKind(DebrisKindID kind) {
    if (didstart == false) { return VANILLA_WINDOW_ERR_DIDNT_START; }
    VANILLA_DebrisKindState* k = getKind(kind);
    if (k == NULL) { return VANILLA_WINDOW_ERR_INVALID_ARGUMENT; }

    /* Its slots die with it: queued as dead debris (zero matrices written next frame). */
    uint32_t kept = 0;
    for (uint32_t i = 0; i < spawnCount; i++) {   /* drop its pending spawns */
        if (spawnSlot[i] >= k->base && spawnSlot[i] < k->base + k->capacity) { continue; }
        spawnHost[kept] = spawnHost[i];
        spawnSlot[kept] = spawnSlot[i];
        kept++;
    }
    spawnCount = kept;
    for (uint32_t s = 0; s < k->used && spawnCount < VANILLA_DEBRIS_SPAWN_LIMIT; s++) {
        memset(&spawnHost[spawnCount], 0, sizeof(VANILLA_GPUDebris));
        spawnSlot[spawnCount++] = k->base + s;
    }
    k->alive = false;
    updateHighWater();
    if (highWater == 0) { spawnCount = 0; }   /* nothing runs any more: no slot is drawn either */
    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT uint32_t VANILLA_spawnDebris(DebrisKindID kind, const VANILLA_DebrisSpawn* spawn) {
    if (didstart == false || spawn == NULL) { return 0; }
    VANILLA_DebrisKindState* k = getKind(kind);
    if (k == NULL) { return 0; }

    uint32_t count = spawn->count;
    if (count > k->capacity) { count = k->capacity; }
    if (count > VANILLA_DEBRIS_SPAWN_LIMIT - spawnCount) { count = VANILLA_DEBRIS_SPAWN_LIMIT - spawnCount; }

    for (uint32_t n = 0; n < count; n++) {
        VANILLA_GPUDebris* d = &spawnHost[spawnCount];
        float b[3], v[3], w[3];
        rndBall(b);
        rndBall(v);
        rndBall(w);
        for (int a = 0; a < 3; a++) {
            d->posLife[a] = spawn->position[a] + b[a] * spawn->positionSpread;
            d->velKind[a] = spawn->velocity[a] + v[a] * spawn->velocitySpread;
            d->spinFlags[a] = w[a] * spawn->spin;
        }
        d->posLife[3] = k->lifetime * (1.0f - spawn->lifetimeJitter * rnd());
        if (d->posLife[3] <= 0.0f) { d->posLife[3] = 1e-3f; }
        const uint32_t kindIndex = (uint32_t)(k - kinds);
        memcpy(&d->velKind[3], &kindIndex, sizeof(kindIndex));
        float q[4];   /* a random orientation */
        rndBall(q);
        q[3] = rnd() * 2.0f - 1.0f;
        const float ql = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        for (int a = 0; a < 4; a++) { d->rot[a] = ql > 1e-6f ? q[a] / ql : (a == 3 ? 1.0f : 0.0f); }
        d->spinFlags[3] = 0.0f;

        spawnSlot[spawnCount++] = k->base + k->head;
        k->head = (k->head + 1) % k->capacity;
        if (k->used < k->capacity) { k->used++; }
    }
    return count;
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_setDebrisColliders(const VANILLA_DebrisCollider* colliders, uint32_t count) {
    if (didstart == false) { return VANILLA_WINDOW_ERR_DIDNT_START; }
    if (colliders == NULL && count > 0) { return VANILLA_WINDOW_ERR_NULL_POINTER; }
    if (count > VANILLA_DEBRIS_COLLIDER_LIMIT) { count = VANILLA_DEBRIS_COLLIDER_LIMIT; }
    for (uint32_t i = 0; i < count; i++) {
        const VANILLA_DebrisCollider* c = &colliders[i];
        VANILLA_GPUDebrisCollider* g = &colliderHost[i];
        memcpy(g->posType, c->position, sizeof(float) * 3);
        g->posType[3] = (float)c->type;
        memcpy(g->rot, c->rotation, sizeof(float) * 4);
        memcpy(g->size, c->size, sizeof(float) * 3);
        g->size[3] = 0.0f;
        memcpy(g->vel, c->velocity, sizeof(float) * 3);
        g->vel[3] = 0.0f;
    }
    colliderCount = count;
    collidersDirty = true;
    return VANILLA_WINDOW_SUCCESS;
}

/* Load-time upload through a temporary staging buffer (blocks). */
static int sdfUpload(VkBuffer dst, const void* data, VkDeviceSize size) {
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
    VkBufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    if (vkCreateBuffer(vulkan.device, &info, NULL, &staging) != VK_SUCCESS) { return 1; }
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(vulkan.device, staging, &requirements);
    stagingMemory = VANILLA_gmmap(&requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    int failed = 1;
    void* mapped = NULL;
    if (stagingMemory != VK_NULL_HANDLE && vkBindBufferMemory(vulkan.device, staging, stagingMemory, 0) == VK_SUCCESS &&
        vkMapMemory(vulkan.device, stagingMemory, 0, size, 0, &mapped) == VK_SUCCESS) {
        memcpy(mapped, data, (size_t)size);
        vkUnmapMemory(vulkan.device, stagingMemory);
        VkCommandBuffer commandBuffer = VANILLA_VK_beginSingleTimeCommands();
        if (commandBuffer != VK_NULL_HANDLE) {
            const VkBufferCopy region = { .srcOffset = 0, .dstOffset = 0, .size = size };
            vkCmdCopyBuffer(commandBuffer, staging, dst, 1, &region);
            failed = VANILLA_VK_endSingleTimeCommands(commandBuffer);
        }
    }
    vkDestroyBuffer(vulkan.device, staging, NULL);
    if (stagingMemory != VK_NULL_HANDLE) { VANILLA_gmunmap(stagingMemory); }
    return failed;
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_setDebrisWorld(const float* triangles, uint32_t triangleCount,
                                                           const VANILLA_DebrisCollider* primitives, uint32_t primitiveCount) {
    if (didstart == false) { return VANILLA_WINDOW_ERR_DIDNT_START; }
    if ((triangles == NULL && triangleCount > 0) || (primitives == NULL && primitiveCount > 0)) { return VANILLA_WINDOW_ERR_NULL_POINTER; }
    if (!debrisActive) { return VANILLA_WINDOW_ERR_INVALID_ARGUMENT; }

    VANILLA_SdfPrimitive* prims = NULL;
    if (primitiveCount > 0) {
        prims = malloc(sizeof(*prims) * primitiveCount);
        if (prims == NULL) { return VANILLA_WINDOW_ERR_ALLOC_FAILED; }
        for (uint32_t i = 0; i < primitiveCount; i++) {
            prims[i].type = primitives[i].type;
            memcpy(prims[i].position, primitives[i].position, sizeof(prims[i].position));
            memcpy(prims[i].rotation, primitives[i].rotation, sizeof(prims[i].rotation));
            memcpy(prims[i].size, primitives[i].size, sizeof(prims[i].size));
        }
    }
    const uint32_t cores = VANILLA_cpuCount();
    VANILLA_Sdf sdf;
    const bool baked = (triangleCount > 0 || primitiveCount > 0) &&
                       VANILLA_sdfBake(triangles, triangleCount, prims, primitiveCount, VANILLA_DEBRIS_SDF_BYTES, cores, &sdf);
    free(prims);

    /* The old grid may still be read by frames in flight: replace it with the GPU idle (a load-time call). */
    vkDeviceWaitIdle(vulkan.device);
    memset(sdfDims, 0, sizeof(sdfDims));
    if (!baked) { return (triangleCount > 0 || primitiveCount > 0) ? VANILLA_WINDOW_ERR_ALLOC_FAILED : VANILLA_WINDOW_SUCCESS; }

    const size_t count = (size_t)sdf.dims[0] * sdf.dims[1] * sdf.dims[2];
    const VkDeviceSize bytes = ((VkDeviceSize)count * sizeof(int16_t) + 3) & ~(VkDeviceSize)3;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (debrisBuffer(bytes, &buffer, &memory) || sdfUpload(buffer, sdf.values, (VkDeviceSize)count * sizeof(int16_t))) {
        debrisBufferDestroy(&buffer, &memory);
        VANILLA_sdfFree(&sdf);
        return VANILLA_WINDOW_ERR_ALLOC_FAILED;
    }
    debrisBufferDestroy(&sdfBuffer, &sdfMemory);
    sdfBuffer = buffer;
    sdfMemory = memory;
    const VkDescriptorBufferInfo info = { sdfBuffer, 0, VK_WHOLE_SIZE };
    const VkWriteDescriptorSet write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = debrisSet, .dstBinding = 4, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &info
    };
    vkUpdateDescriptorSets(vulkan.device, 1, &write, 0, NULL);

    memcpy(sdfOrigin, sdf.origin, sizeof(sdf.origin));
    sdfOrigin[3] = sdf.voxel;
    memcpy(sdfDims, sdf.dims, sizeof(sdf.dims));
    sdfDims[3] = 1;
    VANILLA_sdfFree(&sdf);
    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT void VANILLA_stepDebris(float dt) {
    if (dt > 0.0f && dt < 1.0f) { pendingTime += dt; }
}

VANILLA_EXPORT void VANILLA_setDebrisGravity(Vec3f g) {
    gravity[0] = g.x;
    gravity[1] = g.y;
    gravity[2] = g.z;
}
