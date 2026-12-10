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
 * Rounded window corners (VANILLA_setWindowCornerRadius, main.c).
 *
 * A radius > 0 before start creates a transparent window (GLFW_TRANSPARENT_FRAMEBUFFER, 32-bit visual) and the
 * swapchain uses COMPOSITE_ALPHA_INHERIT when the surface offers it. Every frame the last draw on the swapchain
 * image is one fullscreen triangle (shaders/corners.frag) that writes alpha = coverage of a rounded rectangle and
 * fades the colour with it (premultiplied). Inside the window alpha becomes exactly 1, so semi-transparent UI never
 * shows the desktop through. Maximized / fullscreen windows get radius 0. Without a compositor the corners stay
 * square and nothing else changes.
 * The pipeline is built lazily for the swapchain format and rebuilt when that format changes.
 */

#include "vanilla_window_vulkan_utils.h"
#include "vanilla_window_corners_spv.h"
#include <stdint.h>
#include <stdbool.h>

extern const uint32_t VANILLA_toneMapVertSpv[];   /* vanilla_window_tonemap_spv.h (included by hdr.c) */
extern const size_t VANILLA_toneMapVertSpv_len;

float VANILLA_windowCornerRadiusNow(void);         /* main.c: 0 when maximized / fullscreen / off */
float VANILLA_windowBorderNow(float rgb[3]);       /* main.c: border width (0 = none, also when maximized / fullscreen) */
bool  VANILLA_windowTransparent(void);             /* main.c: window created with a transparent framebuffer */

typedef struct {
    float width, height;
    float radius;
    float borderWidth;
    float color[4];   /* border rgb, a = 1 border pass / 0 mask pass */
} VANILLA_CornersPush;

static VkPipelineLayout cornersLayout   = VK_NULL_HANDLE;
static VkPipeline       cornersPipeline = VK_NULL_HANDLE;
static VkPipeline       borderPipeline  = VK_NULL_HANDLE;
static VkFormat         cornersFormat   = VK_FORMAT_UNDEFINED;
static bool             cornersFailed   = false;   /* creation failed once: do not retry every frame */

void VANILLA_VK_destroyCorners(void) {
    if (cornersPipeline != VK_NULL_HANDLE) { vkDestroyPipeline(vulkan.device, cornersPipeline, NULL); }
    if (borderPipeline != VK_NULL_HANDLE)  { vkDestroyPipeline(vulkan.device, borderPipeline, NULL); }
    borderPipeline = VK_NULL_HANDLE;
    if (cornersLayout != VK_NULL_HANDLE)   { vkDestroyPipelineLayout(vulkan.device, cornersLayout, NULL); }
    cornersPipeline = VK_NULL_HANDLE;
    cornersLayout = VK_NULL_HANDLE;
    cornersFormat = VK_FORMAT_UNDEFINED;
}

static bool VANILLA_VK_createCorners(void) {
    VkPushConstantRange range = { .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT, .offset = 0, .size = sizeof(VANILLA_CornersPush) };
    VkPipelineLayoutCreateInfo layoutInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range
    };
    if (cornersLayout == VK_NULL_HANDLE && vkCreatePipelineLayout(vulkan.device, &layoutInfo, NULL, &cornersLayout) != VK_SUCCESS) {
        cornersLayout = VK_NULL_HANDLE;
        return false;
    }

    VkShaderModuleCreateInfo vertInfo = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = VANILLA_toneMapVertSpv_len * sizeof(uint32_t),
        .pCode = VANILLA_toneMapVertSpv
    };
    VkShaderModuleCreateInfo fragInfo = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = VANILLA_cornersFragSpv_len * sizeof(uint32_t),
        .pCode = VANILLA_cornersFragSpv
    };
    VkShaderModule vert = VK_NULL_HANDLE, frag = VK_NULL_HANDLE;
    if (vkCreateShaderModule(vulkan.device, &vertInfo, NULL, &vert) != VK_SUCCESS) { return false; }
    if (vkCreateShaderModule(vulkan.device, &fragInfo, NULL, &frag) != VK_SUCCESS) {
        vkDestroyShaderModule(vulkan.device, vert, NULL);
        return false;
    }

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,   .module = vert, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = frag, .pName = "main" }
    };
    VkPipelineVertexInputStateCreateInfo vertexInput = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo inputAssembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
    };
    VkPipelineViewportStateCreateInfo viewportState = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1
    };
    VkPipelineRasterizationStateCreateInfo rasterizer = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0f
    };
    VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT
    };
    VkPipelineDepthStencilStateCreateInfo depthStencil = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState borderBlend = {   /* border colour over the frame, alpha untouched */
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT
    };
    VkPipelineColorBlendAttachmentState blend = {
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_ZERO,        /* color = dst * coverage */
        .dstColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,         /* alpha = coverage */
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT
    };
    VkPipelineColorBlendStateCreateInfo colorBlend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &blend
    };
    VkDynamicState dynamicStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dynamicState = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2,
        .pDynamicStates = dynamicStates
    };
    VkPipelineRenderingCreateInfo renderingInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &vulkan.swapchainFormat
    };
    VkGraphicsPipelineCreateInfo pipelineInfo = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &renderingInfo,
        .stageCount = 2,
        .pStages = stages,
        .pVertexInputState = &vertexInput,
        .pInputAssemblyState = &inputAssembly,
        .pViewportState = &viewportState,
        .pRasterizationState = &rasterizer,
        .pMultisampleState = &multisample,
        .pDepthStencilState = &depthStencil,
        .pColorBlendState = &colorBlend,
        .pDynamicState = &dynamicState,
        .layout = cornersLayout,
        .basePipelineIndex = -1
    };

    bool ok = vkCreateGraphicsPipelines(vulkan.device, VK_NULL_HANDLE, 1, &pipelineInfo, NULL, &cornersPipeline) == VK_SUCCESS;
    if (!ok) { cornersPipeline = VK_NULL_HANDLE; }
    if (ok) {
        VkPipelineColorBlendStateCreateInfo borderColorBlend = colorBlend;
        borderColorBlend.pAttachments = &borderBlend;
        pipelineInfo.pColorBlendState = &borderColorBlend;
        ok = vkCreateGraphicsPipelines(vulkan.device, VK_NULL_HANDLE, 1, &pipelineInfo, NULL, &borderPipeline) == VK_SUCCESS;
        if (!ok) {
            borderPipeline = VK_NULL_HANDLE;
            vkDestroyPipeline(vulkan.device, cornersPipeline, NULL);
            cornersPipeline = VK_NULL_HANDLE;
        }
    }
    vkDestroyShaderModule(vulkan.device, vert, NULL);
    vkDestroyShaderModule(vulkan.device, frag, NULL);
    if (ok) { cornersFormat = vulkan.swapchainFormat; }
    return ok;
}

/* Last draw on the swapchain image (layout COLOR_ATTACHMENT_OPTIMAL, before the present barrier). */
void VANILLA_VK_recordCorners(VkCommandBuffer commandBuffer, VkImageView swapchainView) {
    if (!VANILLA_windowTransparent() || cornersFailed) { return; }

    if (cornersPipeline != VK_NULL_HANDLE && cornersFormat != vulkan.swapchainFormat) {
        vkDestroyPipeline(vulkan.device, cornersPipeline, NULL);   /* the frame fence was waited: not in use */
        vkDestroyPipeline(vulkan.device, borderPipeline, NULL);
        cornersPipeline = VK_NULL_HANDLE;
        borderPipeline = VK_NULL_HANDLE;
    }
    if (cornersPipeline == VK_NULL_HANDLE && !VANILLA_VK_createCorners()) {
        printf("[VANILLA] rounded corners: pipeline creation failed, corners stay square\n");
        cornersFailed = true;
        return;
    }

    const VkExtent2D extent = vulkan.swapchainExtent;
    VkRenderingAttachmentInfo target = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = swapchainView,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .resolveMode = VK_RESOLVE_MODE_NONE,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE
    };
    VkRenderingInfo rendering = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { .offset = { 0, 0 }, .extent = extent },
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &target
    };

    /* Earlier passes wrote the image as a color attachment: make those writes visible to this blend. */
    VkMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
    };
    VkDependencyInfo dependency = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &barrier };
    vkCmdPipelineBarrier2(commandBuffer, &dependency);

    vkCmdBeginRendering(commandBuffer, &rendering);

    VkViewport viewport = { .x = 0.0f, .y = 0.0f, .width = (float)extent.width, .height = (float)extent.height, .minDepth = 0.0f, .maxDepth = 1.0f };
    VkRect2D scissor = { .offset = { 0, 0 }, .extent = extent };
    vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
    vkCmdSetScissor(commandBuffer, 0, 1, &scissor);

    float rgb[3] = { 0.0f, 0.0f, 0.0f };
    const float borderWidth = VANILLA_windowBorderNow(rgb);
    VANILLA_CornersPush push = { (float)extent.width, (float)extent.height, VANILLA_windowCornerRadiusNow(), borderWidth,
                                 { rgb[0], rgb[1], rgb[2], 1.0f } };
    if (borderWidth > 0.0f) {   /* border along the rounded edge, then the corner mask cuts both */
        vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, borderPipeline);
        vkCmdPushConstants(commandBuffer, cornersLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
        vkCmdDraw(commandBuffer, 3, 1, 0, 0);
    }
    push.color[3] = 0.0f;
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, cornersPipeline);
    vkCmdPushConstants(commandBuffer, cornersLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vkCmdDraw(commandBuffer, 3, 1, 0, 0);

    vkCmdEndRendering(commandBuffer);
}
