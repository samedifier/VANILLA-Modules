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

#include "vanilla_window_glfw_utils.h"
#include "vanilla_window_vulkan_utils.h"

#include "vanilla_analyzer.h"
#include "vanilla_window_threading.h"
#include "vanilla_window_camera.h"
#include "vanilla_window_input_utils.h"

#include "standardcomponent_utils.h"

#include "vanilla_platform.h"
#include <stdio.h>

uint32_t ANYCOREBuildID = 0;
ANYCORE_Stream* stream  = NULL;
bool didstart = false;

char* applicationName = "main";
char* windowTitle = "main";
bool didWindowTitleSet = true;

uint32_t majorVersion = 1;
uint32_t minorVersion = 0;
uint32_t patchVersion = 0;

unsigned int windowWidth  = 1280;
unsigned int windowHeight = 720;
bool didWindowSizeSet = false;
static bool didWindowDecoratedSet = false;   /* VANILLA_setWindowDecorated after start */
static bool windowFullscreen = false;        /* VANILLA_setWindowFullscreen */
static bool didWindowFullscreenSet = false;
static int  windowedX, windowedY, windowedWidth, windowedHeight;   /* restored when fullscreen ends */
#if defined(_WIN32)
static bool windowCornersChanged = false;   /* Windows: apply the DWM corner / border settings in the next loop */
#endif
static bool didMinimizeSet = false;          /* VANILLA_minimizeWindow */
static bool windowMaximizeRequest = false;   /* VANILLA_setWindowMaximized */
static bool didMaximizeSet = false;
static bool windowMaximized = false;         /* our own maximized state (see the loop) */
static int  restoreX, restoreY, restoreWidth, restoreHeight;   /* the window before maximizing */
extern bool windowDecorated;                 /* vanilla_window_glfw.c */

uint32_t VANILLA_publishedFramebufferWidth = 0, VANILLA_publishedFramebufferHeight = 0;   /* glfw.c getFramebufferSize */
bool VANILLA_framebufferPublished = false;

unsigned int cursorPositionX = 0;
unsigned int cursorPositionY = 0;
bool didCursorPositionSet = false;

unsigned int windowPositionX = 0;
unsigned int windowPositionY = 0;
bool didWindowPositionSet = false;

VANILLA_CursorMode cursorMode;
bool didCursowModeSet;

static VANILLA_CursorShape cursorShape = VANILLA_CURSORSHAPE_ARROW;
static bool didCursorShapeSet = false;
static GLFWcursor* standardCursors[VANILLA_CURSORSHAPE_COUNT];   /* created on first use, freed by glfwTerminate */

bool showWindow = true;
bool didShowWindowSet = true;

VANILLA_ProjectionType projectionType = VANILLA_PROJECTION_PERSPECTIVE;
float orthographicSize = 4.0f;

bool enableVSync = true;
bool didVSyncSet = false;

uint32_t stride = sizeof(Vertex);
uint64_t vertexLimit = 4 * 1024 * 1024;
uint64_t indexLimit  = 6 * 1024 * 1024;

Vec3f skyColor = (Vec3f){ 0.3f, 0.3f, 0.3f };

VANILLA_Camera camera = {
    .posx = 0.0f,
    .posy = 0.0f,
    .posz = -5.0f,

    .targetx = 0.0f,
    .targety = 0.0f,
    .targetz = 1.0f,

    .upx = 0.0f,
    .upy = 1.0f,
    .upz = 0.0f,

    .fov = 1.3962634015954636f,
    .nearPlane = 0.1f,
    .farPlane = 1000.0f,

    .uioffsetx = 0.0f,
    .uioffsety = 0.0f,
};

_Static_assert(sizeof(Vertex) == 64, "Vertex must be 64 bytes (default layout offsets)");

static VANILLA_VertexAttribute defaultAttributes[] = {
    {
        .location = 0,
        .format = VANILLA_VERTEXFORMAT_R32G32B32A32_FLOAT,
        .anycoreOffset = offsetof(Vertex, px),
        .vanillaOffset = 0,
        .size = 4 * sizeof(float)
    },
    {
        .location = 1,
        .format = VANILLA_VERTEXFORMAT_R32G32B32A32_FLOAT,
        .anycoreOffset = offsetof(Vertex, ny),
        .vanillaOffset = 16,
        .size = 4 * sizeof(float)
    },
    {
        .location = 2,
        .format = VANILLA_VERTEXFORMAT_R32G32B32A32_FLOAT,
        .anycoreOffset = offsetof(Vertex, tx),
        .vanillaOffset = 32,
        .size = 4 * sizeof(float)
    },
    {   /* TEXCOORD_1 */
        .location = 3,
        .format = VANILLA_VERTEXFORMAT_R32G32_FLOAT,
        .anycoreOffset = offsetof(Vertex, u1),
        .vanillaOffset = 48,
        .size = 2 * sizeof(float)
    },
    {   /* COLOR_0, RGBA8 */
        .location = 4,
        .format = VANILLA_VERTEXFORMAT_R8G8B8A8_UNORM,
        .anycoreOffset = offsetof(Vertex, color),
        .vanillaOffset = 56,
        .size = sizeof(uint32_t)
    }
};

/* Default: the 64-byte Vertex (main.h), stride = sizeof(Vertex). */
VANILLA_VertexLayout vertexLayout = {
    .attributes = defaultAttributes,
    .attributeCount = 5
};

VANILLA_EXPORT void injectStream(ANYCORE_Stream* s) { stream = s; }

VANILLA_EXPORT void start(uint32_t buildid) {
    ANYCOREBuildID = buildid;
    if (GET_VERSION(buildid) != 1) {
        printf("[VANILLA WINDOW] invalid ANYCORE version\n");
        return;
    }

    if (GET_DIMENSION(buildid) != 2 && GET_DIMENSION(buildid) != 3) {
        printf("[VANILLA WINDOW] invalid ANYCORE dimension\n");
        return;
    }

    if (pipelineInfos == NULL || vulkan.pipelineCount == 0) {
        printf("[VANILLA WINDOW] no pipeline info is given\n");
        return;
    }

    StandardComponent_init(&materialComponent, stream->chunkLimit, sizeof(MaterialID));

    VANILLA_GLFW_init();
    VANILLA_GLFW_createWindow(windowWidth, windowHeight);

    VANILLA_InputInit(g_glfw.window);

    if (VANILLA_VK_init())       { return; }
    if (VANILLA_ThreadingInit()) { return; }

    didstart = true;
}

/* Waits (at most ~20 ms) until the window manager has given the window the requested size: Vulkan's currentExtent
   is read from the X server, so it changes as soon as the resize is applied. Returns at once on surfaces without a
   fixed extent (Wayland) or when the size never comes (refused / clamped by the window manager). */
static void waitForWindowExtent(int width, int height) {
    for (int i = 0; i < 40; i++) {
        VkSurfaceCapabilitiesKHR caps;
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vulkan.physicalDevice, vulkan.surface, &caps) != VK_SUCCESS) { return; }
        if (caps.currentExtent.width == UINT32_MAX) { return; }
        if ((int)caps.currentExtent.width == width && (int)caps.currentExtent.height == height) { return; }
        VANILLA_sleepNs(500000ULL);   /* 0.5 ms */
    }
}

static bool onceinloop = false;
VANILLA_EXPORT void loop() {
    if (didstart == false) { return; }
    if (onceinloop == false) {
        VANILLA_CreateDescriptor();
        if (vulkan.computePipelineCount > 0) {
            VANILLA_VK_createComputeDescriptor();
        }
        if (enablePostProcessing) {
            VANILLA_CreatePostProcessingDescriptor();
        }
    }

    /* The previous frame must be finished on the GPU before the analyzer runs: it writes transforms, alive flags,
       model lookups and vertices straight into memory that frame's commands read (one frame in flight). Without
       this wait, entities rebuilt in one frame (VAML texts on resize) were drawn with half-written matrices:
       mirrored / stretched glyphs. drawFrame's own wait then returns at once. */
    const bool profileTurn = VANILLA_profileActive();
    double profileTime = profileTurn ? VANILLA_profileNow() : 0.0;
    const double profileTurnStart = profileTime;
    if (vulkan.inFlightFence != VK_NULL_HANDLE) {
        vkWaitForFences(vulkan.device, 1, &vulkan.inFlightFence, VK_TRUE, UINT64_MAX);
    }
    VANILLA_VK_profileCollectGpu();   /* the previous frame's timestamps / visible draws (fence just waited) */
    if (profileTurn) { const double now = VANILLA_profileNow(); VANILLA_profileAdd(VANILLA_PROFILE_CPU_GPU_WAIT_MS, now - profileTime); profileTime = now; }

    VANILLA_analyzeStream();
    if (profileTurn) { const double now = VANILLA_profileNow(); VANILLA_profileAdd(VANILLA_PROFILE_CPU_ANALYZE_MS, now - profileTime); profileTime = now; }

    if (didWindowTitleSet) {
        glfwSetWindowTitle(g_glfw.window, windowTitle);
        didWindowTitleSet = false;
    }

    /* Show / hide first: the window is created hidden. */
    if (didShowWindowSet) {
        if (showWindow) { glfwShowWindow(g_glfw.window); }
        else            { glfwHideWindow(g_glfw.window); }
        didShowWindowSet = false;
    }

    /* Frames drawn while the window is visible (fullscreen waits for them, below). */
    static uint32_t visibleFrames = 0;
    if (glfwGetWindowAttrib(g_glfw.window, GLFW_VISIBLE)) { if (visibleFrames < 1000) { visibleFrames++; } }
    else { visibleFrames = 0; }

    /* Borderless fullscreen: the window takes the primary monitor at its CURRENT video mode (no mode switch). The
     * window manager gets the fullscreen state (_NET_WM_STATE_FULLSCREEN on X11), so desktop panels go below it;
     * a plain monitor-sized undecorated window stays under the panel. Leaving it restores position and size.
     * The request waits until the window is mapped and has been drawn windowed for a couple of frames: asked for at
     * start-up (game "Fullscreen" setting) it used to reach the window manager before the window was managed, and
     * the half-applied state left every swapchain OUT_OF_DATE (nothing ever presented). */
    if (didWindowFullscreenSet && visibleFrames >= 3) {
        GLFWmonitor* monitor = glfwGetPrimaryMonitor();
        const GLFWvidmode* mode = monitor != NULL ? glfwGetVideoMode(monitor) : NULL;
        const bool inFullscreen = glfwGetWindowMonitor(g_glfw.window) != NULL;

        if (windowFullscreen && !inFullscreen && mode != NULL) {
            glfwGetWindowPos(g_glfw.window, &windowedX, &windowedY);
            glfwGetWindowSize(g_glfw.window, &windowedWidth, &windowedHeight);
            glfwSetWindowMonitor(g_glfw.window, monitor, 0, 0, mode->width, mode->height, mode->refreshRate);
        }
        else if (!windowFullscreen && inFullscreen) {
            glfwSetWindowMonitor(g_glfw.window, NULL, windowedX, windowedY,
                                 windowedWidth > 0 ? windowedWidth : (int)windowWidth,
                                 windowedHeight > 0 ? windowedHeight : (int)windowHeight, GLFW_DONT_CARE);
        }
        didWindowFullscreenSet = false;   /* the framebuffer size check below recreates the swapchain */
    }


    if (didCursowModeSet) {
        switch (cursorMode) {
            case VANILLA_CURSORMODE_NORMAL:
                glfwSetInputMode(g_glfw.window, GLFW_CURSOR, GLFW_CURSOR_NORMAL);
                break;
            case VANILLA_CURSORMODE_HIDDEN:
                glfwSetInputMode(g_glfw.window, GLFW_CURSOR, GLFW_CURSOR_HIDDEN);
                break;
            case VANILLA_CURSORMODE_DISABLED:
                glfwSetInputMode(g_glfw.window, GLFW_CURSOR, GLFW_CURSOR_DISABLED);
                break;
            default:
                glfwSetInputMode(g_glfw.window, GLFW_CURSOR, GLFW_CURSOR_NORMAL);
                break;
        }
        didCursowModeSet = false;
    }

    if (didCursorShapeSet) {
        static const int glfwShapes[VANILLA_CURSORSHAPE_COUNT] = {
            GLFW_ARROW_CURSOR, GLFW_IBEAM_CURSOR, GLFW_CROSSHAIR_CURSOR, GLFW_POINTING_HAND_CURSOR,
            GLFW_RESIZE_EW_CURSOR, GLFW_RESIZE_NS_CURSOR, GLFW_RESIZE_NWSE_CURSOR, GLFW_RESIZE_NESW_CURSOR,
            GLFW_RESIZE_ALL_CURSOR, GLFW_NOT_ALLOWED_CURSOR
        };

        GLFWcursor* cursor = NULL;   /* NULL = the default arrow */
        if (cursorShape != VANILLA_CURSORSHAPE_ARROW) {
            if (standardCursors[cursorShape] == NULL) {
                standardCursors[cursorShape] = glfwCreateStandardCursor(glfwShapes[cursorShape]);   /* NULL if the theme lacks it */
            }
            cursor = standardCursors[cursorShape];
        }
        glfwSetCursor(g_glfw.window, cursor);
        didCursorShapeSet = false;
    }

    /* A new MSAA sample count rebuilds pipelines/targets here, between frames. */
    VANILLA_VK_applyAntiAliasingChanges();

    /* Draw FIRST, with the swapchain whose size the app was given for this frame (published at the end of our
       previous turn): the UI it laid out matches the image exactly. Resizing the swapchain before drawing (old
       order) drew a layout made for the old size into the new one: panels stretched / out of line on fast resizes. */
    const bool publishedMinimized = VANILLA_framebufferPublished &&
        (VANILLA_publishedFramebufferWidth == 0 || VANILLA_publishedFramebufferHeight == 0);
    double profileDrawTime = 0.0;
    if (!publishedMinimized) {
        const double drawStart = profileTurn ? VANILLA_profileNow() : 0.0;
        VANILLA_VK_drawFrame();
        if (profileTurn) { profileDrawTime = VANILLA_profileNow() - drawStart; }
    }
    VANILLA_GLFW_pollEvents();

    /* Window moves / resizes asked for by the app since our last turn: applied AFTER drawing (the frame just drawn
       was laid out for the old size and position). A new size is then waited for, so the swapchain built below and
       the size published to the app match the window the next frame is shown in. */
    int requestedWidth = 0, requestedHeight = 0;
    /* Minimize = the window manager's iconify. Maximize is done here: a non-resizable window (the editor draws its own
     * borders) has min size = max size on X11, so the window manager refuses _NET_WM_STATE_MAXIMIZED. The window takes
     * the work area (panels excluded) of the monitor its centre is on; restoring puts the old position / size back.
     * The framebuffer size check below recreates the swapchain. */
    if (didMinimizeSet) { glfwIconifyWindow(g_glfw.window); didMinimizeSet = false; }
#if defined(_WIN32)
    if (windowCornersChanged) { windowCornersChanged = false; VANILLA_GLFW_applyWin32Corners(); }
#endif
    if (didMaximizeSet) {
        didMaximizeSet = false;
        if (windowMaximizeRequest && !windowMaximized) {
            int x = 0, y = 0, w = 0, h = 0;
            glfwGetWindowPos(g_glfw.window, &x, &y);
            glfwGetWindowSize(g_glfw.window, &w, &h);
            int monitorCount = 0;
            GLFWmonitor** monitors = glfwGetMonitors(&monitorCount);
            GLFWmonitor* chosen = glfwGetPrimaryMonitor();
            for (int m = 0; m < monitorCount; m++) {   /* the monitor under the window's centre */
                int mx = 0, my = 0;
                glfwGetMonitorPos(monitors[m], &mx, &my);
                const GLFWvidmode* mode = glfwGetVideoMode(monitors[m]);
                if (mode != NULL && x + w / 2 >= mx && x + w / 2 < mx + mode->width && y + h / 2 >= my && y + h / 2 < my + mode->height) { chosen = monitors[m]; break; }
            }
            int ax = 0, ay = 0, aw = 0, ah = 0;
            if (chosen != NULL) { glfwGetMonitorWorkarea(chosen, &ax, &ay, &aw, &ah); }
            if (aw > 0 && ah > 0) {
                restoreX = x; restoreY = y; restoreWidth = w; restoreHeight = h;
                glfwSetWindowPos(g_glfw.window, ax, ay);
                glfwSetWindowSize(g_glfw.window, aw, ah);
                requestedWidth = aw; requestedHeight = ah;
                windowPositionX = (unsigned int)ax; windowPositionY = (unsigned int)ay;
                windowWidth = (unsigned int)aw;     windowHeight = (unsigned int)ah;
                windowMaximized = true;
            }
        }
        else if (!windowMaximizeRequest && windowMaximized && restoreWidth > 0 && restoreHeight > 0) {
            glfwSetWindowPos(g_glfw.window, restoreX, restoreY);
            glfwSetWindowSize(g_glfw.window, restoreWidth, restoreHeight);
            requestedWidth = restoreWidth; requestedHeight = restoreHeight;
            windowPositionX = (unsigned int)(restoreX > 0 ? restoreX : 0); windowPositionY = (unsigned int)(restoreY > 0 ? restoreY : 0);
            windowWidth = (unsigned int)restoreWidth; windowHeight = (unsigned int)restoreHeight;
            windowMaximized = false;
        }
    }

    if (didWindowDecoratedSet) {
        glfwSetWindowAttrib(g_glfw.window, GLFW_DECORATED, windowDecorated ? GLFW_TRUE : GLFW_FALSE);
        glfwSetWindowAttrib(g_glfw.window, GLFW_RESIZABLE, windowDecorated ? GLFW_TRUE : GLFW_FALSE);
        didWindowDecoratedSet = false;
    }

    if (didWindowPositionSet) {
        glfwSetWindowPos(g_glfw.window, windowPositionX, windowPositionY);
        didWindowPositionSet = false;
    }

    if (didCursorPositionSet) {
        glfwSetCursorPos(g_glfw.window, (double)cursorPositionX, (double)cursorPositionY);
        didCursorPositionSet = false;
    }

    if (didWindowSizeSet) {
        glfwSetWindowSize(g_glfw.window, windowWidth, windowHeight);
        requestedWidth = (int)windowWidth; requestedHeight = (int)windowHeight;
        didWindowSizeSet = false;   /* the size check below picks up the change once the window has it */
    }
    if (requestedWidth > 0 && requestedHeight > 0) { waitForWindowExtent(requestedWidth, requestedHeight); }

    /* Then the window's current size decides the swapchain for the NEXT frame, and that size is published to the
       app. Until our next turn the swapchain stays as it is, so app layout and drawn image never disagree; if the
       window changed meanwhile, the next frame is simply one size behind (acquire: SUBOPTIMAL / OUT_OF_DATE). */
    /*
     * The surface is the truth: Vulkan's currentExtent is the size the swapchain must have right now (the window
     * manager applies resize requests whenever it does; acquire / present report OUT_OF_DATE / SUBOPTIMAL too).
     * GLFW's framebuffer size can disagree with it during a resize, so it is only the fallback for surfaces whose
     * size is chosen by the swapchain (currentExtent = 0xFFFFFFFF, e.g. Wayland).
     * 0 x 0 = minimized: nothing is drawn until the window comes back.
     */
    int framebufferWidth = 0, framebufferHeight = 0;
    VkSurfaceCapabilitiesKHR surfaceCapabilities;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vulkan.physicalDevice, vulkan.surface, &surfaceCapabilities) == VK_SUCCESS &&
        surfaceCapabilities.currentExtent.width != UINT32_MAX) {
        framebufferWidth  = (int)surfaceCapabilities.currentExtent.width;
        framebufferHeight = (int)surfaceCapabilities.currentExtent.height;
    } else {
        glfwGetFramebufferSize(g_glfw.window, &framebufferWidth, &framebufferHeight);
    }
    const bool minimized = framebufferWidth <= 0 || framebufferHeight <= 0;

    if (!minimized) {
        const bool sizeChanged =
            (uint32_t)framebufferWidth  != vulkan.swapchainExtent.width ||
            (uint32_t)framebufferHeight != vulkan.swapchainExtent.height;

        if (sizeChanged || didVSyncSet || VANILLA_VK_swapchainOutOfDate) {
            const int recreateResult = VANILLA_VK_recreateSwapchain();
            if (!recreateResult) {
                didVSyncSet = false;
            }
        }
    }
    
    /* The size the app sees until our next turn (VANILLA_getFramebufferSize): decided here, in the module's turn,
       from the swapchain just (re)built, so one app frame never mixes two sizes while the window is resized. */
    if (minimized) { VANILLA_publishedFramebufferWidth = 0; VANILLA_publishedFramebufferHeight = 0; }
    else           { VANILLA_publishedFramebufferWidth = vulkan.swapchainExtent.width; VANILLA_publishedFramebufferHeight = vulkan.swapchainExtent.height; }
    VANILLA_framebufferPublished = true;

    if (profileTurn) {   /* window = everything outside the GPU wait, the analyzer and the draw */
        const double now = VANILLA_profileNow();
        VANILLA_profileAdd(VANILLA_PROFILE_CPU_WINDOW_MS, (now - profileTime) - profileDrawTime);
        VANILLA_profileAdd(VANILLA_PROFILE_CPU_TURN_MS, now - profileTurnStart);
    }
    VANILLA_profileEndTurn();

    onceinloop = true;
}

VANILLA_EXPORT void clean() {
    VANILLA_ThreadingShutdown();
    vkDeviceWaitIdle(vulkan.device);

    VANILLA_VK_destroySyncObjects();

    VANILLA_VK_destroyCaptures();   /* before the textures / HDR resources: their images sit in texture slots */
    VANILLA_VK_destroyCommandBuffers();
    VANILLA_VK_destroyCulling();
    VANILLA_VK_profileDestroy();
    VANILLA_VK_destroySkinning();
    VANILLA_VK_destroyDebris();
    VANILLA_VK_cleanupIndirectBuffer();
    VANILLA_VK_destroyAliveFlagsBuffer();
    VANILLA_VK_destroyGrid();
    VANILLA_VK_destroyEnvironment();
    VANILLA_VK_destroyShadows();
    VANILLA_VK_destroyLightning();

    VANILLA_VK_destroyCommandPool();

    VANILLA_VK_destroyDepthResources();

    if (enablePostProcessing) {
        VANILLA_VK_destroyPostProcessingPipeline();
        VANILLA_VK_destroyPostProcessingPipelineLayout();

        VANILLA_CleanupPostProcessingDescriptor();

        VANILLA_VK_destroyPostProcessingImages();
        VANILLA_VK_destroyPipelineImages();
    }

    if (vulkan.computePipelineCount > 0) {
        VANILLA_VK_destroyComputePipelines();
        VANILLA_VK_destroyComputeDescriptor();
        VANILLA_VK_destroyComputeBuffers();
    }

    VANILLA_VK_destroyMsaaTargets();
    VANILLA_VK_destroyHdr();
    VANILLA_VK_destroyCorners();
    VANILLA_VK_destroyFreeze();
    VANILLA_VK_destroyPipeline();
    VANILLA_VK_destroyPipelineLayout();

    VANILLA_CleanupDescriptor();

    if (vulkan.vramModelList != NULL) {
        VANILLA_munmap(vulkan.vramModelList, stream->chunkLimit * CHUNKSIZE * sizeof(uint32_t));
        vulkan.vramModelList = NULL;
    }

    VANILLA_CleanupPersistentBuffers(vulkan.device);

    VANILLA_VK_destroyImageViews();
    VANILLA_VK_destroySwapchain();

    VANILLA_VK_destroyMaterialBuffer();

    VANILLA_destroySamplers();
    VANILLA_VK_texturefree();

    VANILLA_VK_destroyLogicalDevice();

    VANILLA_VK_destroySurface();

    VANILLA_VK_destroyInstance();

    StandardComponent_free(&materialComponent);
    VANILLA_GLFW_shutdown();
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_setAppName(const char* appName) {
    if (didstart)        { return VANILLA_WINDOW_ERR_ALREADY_STARTED; }
    if (appName == NULL) { return VANILLA_WINDOW_ERR_NULL_POINTER; }
    applicationName = (char*)appName;

    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_setWindowTitle(const char* title) {
    if (title == NULL) { return VANILLA_WINDOW_ERR_NULL_POINTER; }
    windowTitle = (char*)title;
    didWindowTitleSet = true;

    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_setAppVersion(const uint32_t major, const uint32_t minor, const uint32_t patch) {
    if (didstart) { return VANILLA_WINDOW_ERR_ALREADY_STARTED; }
    majorVersion = major;
    minorVersion = minor;
    patchVersion = patch;

    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT void VANILLA_setWindowSize(unsigned int width, unsigned int height) {
    windowWidth  = width;
    windowHeight = height;
    didWindowSizeSet = true;
    windowMaximized = false;   /* resized by hand: no longer maximized */
}

/* OS title bar / borders and OS resizing (games). Default off (the editor draws its own). Before start it is the
 * creation hint; after start the next loop applies it to the window (glfwSetWindowAttrib), before a position /
 * size set in the same frame (fullscreen: decorations off, then monitor-sized window at 0,0). */
VANILLA_EXPORT void VANILLA_setWindowDecorated(bool decorated) {
    windowDecorated = decorated;
    if (didstart) { didWindowDecoratedSet = true; }
}

/* Borderless fullscreen on the primary monitor (applied by the next loop; before start = from the first frame). */
VANILLA_EXPORT void VANILLA_setWindowFullscreen(bool fullscreen) {
    windowFullscreen = fullscreen;
    didWindowFullscreenSet = true;
}

VANILLA_EXPORT bool VANILLA_isWindowFullscreen(void) {
    return windowFullscreen;
}

/* Rounded corners (vanilla_window_vulkan_corners.c). A radius > 0 set before start makes the window transparent;
 * after start only the radius changes (a window created opaque stays square). */
static float windowCornerRadius = 0.0f;
static bool  windowTransparent = false;

/* Windows: the window stays opaque; DWM rounds its corners (Windows 11, vanilla_window_glfw.c), the radius only
   says on / off there. */
VANILLA_EXPORT void VANILLA_setWindowCornerRadius(float pixels) {
    windowCornerRadius = pixels > 0.0f ? pixels : 0.0f;
#if defined(_WIN32)
    windowCornersChanged = true;
#else
    if (!didstart) { windowTransparent = windowCornerRadius > 0.0f; }
#endif
}

float VANILLA_windowCornerRadiusWanted(void) { return windowCornerRadius; }

bool VANILLA_windowTransparent(void) { return windowTransparent; }

/* vanilla_window_glfw.c after creating the window: did the window system really give alpha? (GLFW 3.4 on X11 gives a
 * 32-bit visual only to GL / EGL windows, never to Vulkan ones.) No alpha = corners stay square, no extra pass. */
void VANILLA_windowTransparencyResult(bool transparent) {
    if (windowTransparent && !transparent) {
        printf("[VANILLA] rounded corners: no alpha channel (fullscreen start or no 32-bit visual), corners stay square\n");
        windowTransparent = false;
    }
}

/* Window border drawn by the module along the (rounded) edge; colour like a material baseColor (written as is).
 * Only on transparent windows (same pass as the corners); hidden when maximized / fullscreen. */
static float windowBorderWidth = 0.0f;
static float windowBorderColor[3] = { 0.0f, 0.0f, 0.0f };

VANILLA_EXPORT void VANILLA_setWindowBorder(float pixels, float r, float g, float b) {
    windowBorderWidth = pixels > 0.0f ? pixels : 0.0f;
    windowBorderColor[0] = r; windowBorderColor[1] = g; windowBorderColor[2] = b;
#if defined(_WIN32)
    windowCornersChanged = true;
#endif
}

/* Windows: DWM border wish (width 0 = none). */
float VANILLA_windowBorderWanted(float rgb[3]) {
    rgb[0] = windowBorderColor[0]; rgb[1] = windowBorderColor[1]; rgb[2] = windowBorderColor[2];
    return windowBorderWidth;
}

/* true when the module draws the window border (the app hides its own then). */
VANILLA_EXPORT bool VANILLA_isWindowBorderDrawn(void) {
    return windowTransparent && windowBorderWidth > 0.0f;
}

float VANILLA_windowBorderNow(float rgb[3]) {
    rgb[0] = windowBorderColor[0]; rgb[1] = windowBorderColor[1]; rgb[2] = windowBorderColor[2];
    return (windowMaximized || windowFullscreen) ? 0.0f : windowBorderWidth;
}

float VANILLA_windowCornerRadiusNow(void) {
    return (windowMaximized || windowFullscreen) ? 0.0f : windowCornerRadius;
}

/* Minimize (iconify) the window; applied by the next loop. */
VANILLA_EXPORT void VANILLA_minimizeWindow(void) {
    didMinimizeSet = true;
}

/* Maximize / restore; applied by the next loop. */
VANILLA_EXPORT void VANILLA_setWindowMaximized(bool maximized) {
    windowMaximizeRequest = maximized;
    didMaximizeSet = true;
}

/* The state the last loop saw. */
VANILLA_EXPORT bool VANILLA_isWindowMaximized(void) {
    return windowMaximized;
}

VANILLA_EXPORT void VANILLA_setWindowPosition(unsigned int x, unsigned int y) {
    windowPositionX = x;
    windowPositionY = y;
    didWindowPositionSet = true;
}

/* Normal / hidden / disabled (captured, for camera control). Applied by the next loop. */
VANILLA_EXPORT void VANILLA_setCursorMode(VANILLA_CursorMode mode) {
    cursorMode = mode;
    didCursowModeSet = true;
}

/* Cursor image over the window (resize arrows, text beam, ...). Applied by the next loop; repeats are free. */
VANILLA_EXPORT void VANILLA_setCursorShape(VANILLA_CursorShape shape) {
    if ((unsigned int)shape >= VANILLA_CURSORSHAPE_COUNT) { return; }
    if (shape == cursorShape) { return; }

    cursorShape = shape;
    didCursorShapeSet = true;
}

VANILLA_EXPORT void VANILLA_setCursorPosition(unsigned int x, unsigned int y) {
    cursorPositionX = x;
    cursorPositionY = y;
    didCursorPositionSet = true;
}

VANILLA_EXPORT void VANILLA_showWindow() {
    if (showWindow == true) { return; }
    showWindow = true;
    didShowWindowSet = true;
}
VANILLA_EXPORT void VANILLA_hideWindow() {
    if (showWindow == false) { return; }
    showWindow = false;
    didShowWindowSet = true;
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_setVertexLimit(uint64_t limit) {
    if (didstart) { return VANILLA_WINDOW_ERR_ALREADY_STARTED; }
    if (limit <= 0) { limit = 1; }
    vertexLimit = limit;

    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_setIndexLimit(uint64_t limit) {
    if (didstart) { return VANILLA_WINDOW_ERR_ALREADY_STARTED; }
    if (limit <= 0) { limit = 1; }
    indexLimit = limit;

    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_setVertexLayout(uint32_t _stride, const VANILLA_VertexAttribute* attributes, uint32_t attributeCount) {
    if (didstart) { return VANILLA_WINDOW_ERR_ALREADY_STARTED; }
    stride = _stride;
    vertexLayout.attributes = attributes;
    vertexLayout.attributeCount = attributeCount;

    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT void VANILLA_setSkyColor(Vec3f color) {
    skyColor.x = color.x;
    skyColor.y = color.y;
    skyColor.z = color.z;
}

VANILLA_EXPORT void VANILLA_setCameraPosition(Vec3f position) {
    camera.posx = position.x;
    camera.posy = position.y;
    camera.posz = position.z;
}

VANILLA_EXPORT void VANILLA_setCameraUIOffset(float offsetx, float offsety) {
    camera.uioffsetx = offsetx;
    camera.uioffsety = offsety;
}

VANILLA_EXPORT void VANILLA_setCameraTarget(Vec3f target) {
    camera.targetx = target.x;
    camera.targety = target.y;
    camera.targetz = target.z;
}

VANILLA_EXPORT void VANILLA_setCameraUp(Vec3f up) {
    camera.upx = up.x;
    camera.upy = up.y;
    camera.upz = up.z;
}

VANILLA_EXPORT void VANILLA_setCameraFOV(float degree) { camera.fov = degree * ((float)VANILLA_PI / 180.0f); }
VANILLA_EXPORT void VANILLA_setCameraNear(float nearPlane) { camera.nearPlane = nearPlane; }
VANILLA_EXPORT void VANILLA_setCameraFar(float farPlane) { camera.farPlane = farPlane; }

VANILLA_EXPORT void VANILLA_setCameraProjection(VANILLA_ProjectionType projection, float _orthographicSize) {
    projectionType = projection;
    orthographicSize = _orthographicSize;
}

VANILLA_EXPORT void VANILLA_enableVSync()  { enableVSync = true;  didVSyncSet = true; }
VANILLA_EXPORT void VANILLA_disableVSync() { enableVSync = false; didVSyncSet = true; }

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_notifyNewChunkAlloc(void) {
    StandardComponent_RESULT scresult;

    scresult = StandardComponent_allocNewChunk(&materialComponent);
    if (scresult != STANDARDCOMPONENT_SUCCESS) { return 1; }// return scresult; }

    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT VANILLA_WINDOW_RESULT VANILLA_notifyLastChunkFree(void) {
    StandardComponent_RESULT scresult;

    scresult = StandardComponent_freeLastChunk(&materialComponent);
    if (scresult != STANDARDCOMPONENT_SUCCESS) { return 1; }// return scresult; }

    return VANILLA_WINDOW_SUCCESS;
}

VANILLA_EXPORT uint32_t VANILLA_getVersion() { return VANILLA_VERSION; }

VANILLA_EXPORT uint64_t VANILLA_getVertexLimit(void) { return vertexLimit; }
VANILLA_EXPORT uint64_t VANILLA_getIndexLimit(void)  { return indexLimit; }

VANILLA_EXPORT bool VANILLA_isVSyncEnabled(void) { return enableVSync; }
