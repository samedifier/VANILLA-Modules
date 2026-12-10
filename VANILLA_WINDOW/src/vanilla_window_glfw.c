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

#include "vanilla_window_glfw.h"

#if defined(_WIN32)
    #define GLFW_EXPOSE_NATIVE_WIN32
    #include <GLFW/glfw3native.h>
    #include <dwmapi.h>
#endif

#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>

VANILLA_GLFW_State g_glfw;

double scrollOffsetX = 0.0;
double scrollOffsetY = 0.0;

static uint16_t g_textInputBuffer[4096];
static uint32_t g_textInputCount = 0;

static void VANILLA_GLFW_charCallback(GLFWwindow* window, unsigned int codepoint) {
    if (codepoint <= 0xFFFF) {
        if (g_textInputCount >= 4096)
            return;

        g_textInputBuffer[g_textInputCount++] = (uint16_t)codepoint;
    }
    else if (codepoint <= 0x10FFFF) {
        if (g_textInputCount + 1 >= 4096) { return; }

        codepoint -= 0x10000;

        g_textInputBuffer[g_textInputCount++] = 0xD800 + (codepoint >> 10);
        g_textInputBuffer[g_textInputCount++] = 0xDC00 + (codepoint & 0x3FF);
    }
}

/*
 * Wayland never lets a client read or set its window position, which the editor-drawn title bar (move) and
 * resize borders (left / top edges) need. On a Wayland session with XWayland (DISPLAY set) the window runs on
 * X11 instead, where everything works the same as on an X11 session. Without XWayland GLFW uses native
 * Wayland: right / bottom resizing still works, moving and left / top resizing do not.
 */
static void VANILLA_GLFW_choosePlatform(void) {
    const char* waylandDisplay = getenv("WAYLAND_DISPLAY");
    const char* sessionType    = getenv("XDG_SESSION_TYPE");
    const char* x11Display     = getenv("DISPLAY");

    const bool wayland = (waylandDisplay != NULL && waylandDisplay[0] != '\0') ||
                         (sessionType != NULL && strcmp(sessionType, "wayland") == 0);
    if (!wayland) { return; }

    if (x11Display != NULL && x11Display[0] != '\0' && glfwPlatformSupported(GLFW_PLATFORM_X11)) {
        glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
    }
    else {
        printf("[VANILLA WINDOW] Wayland session without XWayland: native Wayland, moving the window and "
               "resizing from the left / top edges are not available\n");
    }
}

bool VANILLA_GLFW_init(void) {
    memset(&g_glfw, 0, sizeof(g_glfw));

    VANILLA_GLFW_choosePlatform();

    if (!glfwInit()) {
        printf("[VANILLA] GLFW initialization failed\n");
        return false;
    }

    return true;
}

/*
 * Files dropped on the window (from a file manager): collected by the drop callback during this poll, readable by the
 * app until the next poll (the app loop and the module loop never run at the same time, so no lock).
 */
static char**   g_droppedFiles = NULL;
static uint32_t g_droppedFileCount = 0;
static double   g_dropX = 0.0, g_dropY = 0.0;

static void clearDroppedFiles(void) {
    for (uint32_t i = 0; i < g_droppedFileCount; i++) { free(g_droppedFiles[i]); }
    free(g_droppedFiles);
    g_droppedFiles = NULL;
    g_droppedFileCount = 0;
}

static void VANILLA_GLFW_dropCallback(GLFWwindow* window, int count, const char** paths) {
    if (count <= 0 || paths == NULL) { return; }
    char** grown = realloc(g_droppedFiles, sizeof(char*) * (g_droppedFileCount + (uint32_t)count));
    if (grown == NULL) { return; }
    g_droppedFiles = grown;
    for (int i = 0; i < count; i++) {
        if (paths[i] == NULL) { continue; }
        const size_t length = strlen(paths[i]);
        char* copy = malloc(length + 1);
        if (copy == NULL) { continue; }
        memcpy(copy, paths[i], length + 1);
        g_droppedFiles[g_droppedFileCount++] = copy;
    }
    glfwGetCursorPos(window, &g_dropX, &g_dropY);
}

void VANILLA_GLFW_pollEvents(void) {
    g_textInputCount = 0;
    clearDroppedFiles();   /* last frame's drops were the app's to read */
    glfwPollEvents();
}

/* Files dropped this frame (absolute paths, valid until the next frame). */
VANILLA_EXPORT uint32_t VANILLA_getDroppedFileCount(void) { return g_droppedFileCount; }

VANILLA_EXPORT const char* VANILLA_getDroppedFile(uint32_t index) {
    return index < g_droppedFileCount ? g_droppedFiles[index] : NULL;
}

/* Cursor position (window pixels) where they were dropped. */
VANILLA_EXPORT void VANILLA_getDropPosition(unsigned int* x, unsigned int* y) {
    if (x != NULL) { *x = g_dropX > 0.0 ? (unsigned int)g_dropX : 0u; }
    if (y != NULL) { *y = g_dropY > 0.0 ? (unsigned int)g_dropY : 0u; }
}

/* VANILLA_setWindowDecorated (main.c): the OS title bar / borders + OS resizing. Off by default (the editor draws
   its own decorations and resizes through setWindowSize). */
bool windowDecorated = false;

bool VANILLA_windowTransparent(void);   /* main.c: VANILLA_setWindowCornerRadius before start */
void VANILLA_windowTransparencyResult(bool transparent);
bool VANILLA_isWindowFullscreen(void);


/* VANILLA_setWindowStartSize: the window is CREATED at a size from the primary monitor (no resize after start:
   resizing an undecorated, non-resizable X11 window at run time left NVIDIA swapchains OUT_OF_DATE for good). */
static float startWidthFraction = 0.0f, startAspect = 0.0f, startMaxHeightFraction = 0.0f;

VANILLA_EXPORT void VANILLA_setWindowStartSize(float widthFraction, float aspect, float maxHeightFraction) {
    startWidthFraction = widthFraction;
    startAspect = aspect;
    startMaxHeightFraction = maxHeightFraction;
}

int VANILLA_GLFW_createWindow(unsigned int width, unsigned int height) {
    if (startWidthFraction > 0.0f && startAspect > 0.0f) {
        GLFWmonitor* monitor = glfwGetPrimaryMonitor();
        const GLFWvidmode* mode = monitor != NULL ? glfwGetVideoMode(monitor) : NULL;
        if (mode != NULL) {
            float w = (float)mode->width * startWidthFraction, h = w / startAspect;
            const float maxH = (float)mode->height * (startMaxHeightFraction > 0.0f ? startMaxHeightFraction : 1.0f);
            if (h > maxH) { h = maxH; }
            width = (unsigned int)w; height = (unsigned int)h;
            windowWidth = width; windowHeight = height;
            int mx = 0, my = 0;
            glfwGetMonitorPos(monitor, &mx, &my);
            windowPositionX = (unsigned int)(mx + (mode->width - (int)width) / 2);
            windowPositionY = (unsigned int)(my + (mode->height - (int)height) / 2);
        }
    }
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_DECORATED, windowDecorated ? GLFW_TRUE : GLFW_FALSE);
    glfwWindowHint(GLFW_RESIZABLE, windowDecorated ? GLFW_TRUE : GLFW_FALSE);
    /* Rounded corners need an alpha channel (32-bit visual, bundled GLFW). Only for windowed windows: a window that
       starts fullscreen stays opaque (cheaper for the compositor; it never shows corners). */
    glfwWindowHint(GLFW_TRANSPARENT_FRAMEBUFFER, (VANILLA_windowTransparent() && !VANILLA_isWindowFullscreen()) ? GLFW_TRUE : GLFW_FALSE);

    g_glfw.window = glfwCreateWindow((int)width, (int)height, windowTitle, NULL, NULL);
    glfwHideWindow(g_glfw.window);
    if (g_glfw.window) { VANILLA_windowTransparencyResult(glfwGetWindowAttrib(g_glfw.window, GLFW_TRANSPARENT_FRAMEBUFFER) == GLFW_TRUE); }

    if (!g_glfw.window) {
        printf("[VANILLA] GLFW window creation failed\n");
        glfwTerminate();
        return 1;
    }

    if (startWidthFraction > 0.0f) { glfwSetWindowPos(g_glfw.window, (int)windowPositionX, (int)windowPositionY); }   /* before it is shown */
#if defined(_WIN32)
    VANILLA_GLFW_applyWin32Corners();
#endif
    glfwSetCharCallback(g_glfw.window, VANILLA_GLFW_charCallback);
    glfwSetDropCallback(g_glfw.window, VANILLA_GLFW_dropCallback);
    return 0;
}

#if defined(_WIN32)
float VANILLA_windowCornerRadiusWanted(void);   /* main.c */
float VANILLA_windowBorderWanted(float rgb[3]);

/* Windows 11: DWM rounds the window (VANILLA_setWindowCornerRadius > 0) and draws its 1 px border in the
   VANILLA_setWindowBorder colour; maximized / fullscreen windows are square by themselves. Windows 10 ignores both
   attributes (square corners, as before). */
void VANILLA_GLFW_applyWin32Corners(void) {
    if (g_glfw.window == NULL) { return; }
    HWND hwnd = glfwGetWin32Window(g_glfw.window);
    if (hwnd == NULL) { return; }

    const DWORD corner = VANILLA_windowCornerRadiusWanted() > 0.0f ? 2 /* DWMWCP_ROUND */ : 1 /* DWMWCP_DONOTROUND */;
    DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof(corner));

    float rgb[3];
    const float width = VANILLA_windowBorderWanted(rgb);
    COLORREF color = 0xFFFFFFFEu;   /* DWMWA_COLOR_NONE */
    if (width > 0.0f) {
        BYTE c[3];
        for (int i = 0; i < 3; i++) { const float v = rgb[i] < 0.0f ? 0.0f : (rgb[i] > 1.0f ? 1.0f : rgb[i]); c[i] = (BYTE)(v * 255.0f + 0.5f); }
        color = RGB(c[0], c[1], c[2]);
    }
    DwmSetWindowAttribute(hwnd, 34 /* DWMWA_BORDER_COLOR */, &color, sizeof(color));
}
#endif

void VANILLA_GLFW_shutdown(void) {
    clearDroppedFiles();
    if (g_glfw.window){
        glfwDestroyWindow(g_glfw.window);
        g_glfw.window = NULL;
    }

    glfwTerminate();
    memset(&g_glfw, 0, sizeof(g_glfw));
}

///

VANILLA_EXPORT const char* VANILLA_getWindowTitle(void) {
    return windowTitle;
}

VANILLA_EXPORT void VANILLA_getWindowSize(unsigned int* width, unsigned int* height) {
    if (width == NULL || height == NULL) { return; }

    if (width)  { *width  = windowWidth; }
    if (height) { *height = windowHeight; }
}

VANILLA_EXPORT void VANILLA_getWindowPosition(unsigned int* x, unsigned int* y) {
    if (x == NULL || y == NULL) { return; }

    if (x) { *x = windowPositionX; }
    if (y) { *y = windowPositionY; }
}

VANILLA_EXPORT void VANILLA_getCursorPosition(unsigned int* x, unsigned int* y) {
    if (x == NULL || y == NULL) { return; }

    double dx, dy;
    glfwGetCursorPos(g_glfw.window, &dx, &dy);

    /* Left of / above the window the position is negative: clamp instead of wrapping around. */
    if (x) { *x = dx > 0.0 ? (unsigned int)dx : 0u; }
    if (y) { *y = dy > 0.0 ? (unsigned int)dy : 0u; }
}

/*
 * Cursor position on the desktop (window position + cursor position in the window), signed: stays correct
 * while the cursor is outside the window, and uses the window's ACTUAL position (getWindowPosition returns
 * the last requested one, applied by the next loop). Use it to drag / resize the window.
 */
VANILLA_EXPORT void VANILLA_getGlobalCursorPosition(int* x, int* y) {
    if (x == NULL || y == NULL) { return; }

    int wx = 0, wy = 0;
    double dx, dy;
    glfwGetWindowPos(g_glfw.window, &wx, &wy);
    glfwGetCursorPos(g_glfw.window, &dx, &dy);

    *x = wx + (int)floor(dx);
    *y = wy + (int)floor(dy);
}

extern uint32_t VANILLA_publishedFramebufferWidth, VANILLA_publishedFramebufferHeight;   /* main.c loop */
extern bool VANILLA_framebufferPublished;

/*
 * The window's framebuffer size in pixels = the swapchain size the module decided in its last turn (main.c loop).
 * It does not change during an app frame, so every layout in that frame uses the same size even while the window
 * is being resized (a live glfwGetFramebufferSize asks the X server and could change between two calls).
 * Before the first loop: the live size. 0 x 0 = minimized. getWindowSize returns the last requested size instead.
 */
VANILLA_EXPORT void VANILLA_getFramebufferSize(unsigned int* width, unsigned int* height) {
    if (width == NULL || height == NULL) { return; }

    if (VANILLA_framebufferPublished) {
        *width  = VANILLA_publishedFramebufferWidth;
        *height = VANILLA_publishedFramebufferHeight;
        return;
    }

    int w = 0, h = 0;
    glfwGetFramebufferSize(g_glfw.window, &w, &h);

    *width  = w > 0 ? (unsigned int)w : 0u;
    *height = h > 0 ? (unsigned int)h : 0u;
}

VANILLA_EXPORT bool VANILLA_isWindowVisible(void) {
    return showWindow;
}

VANILLA_EXPORT void VANILLA_getMonitorSize(unsigned int* width, unsigned int* height) {
    if (width == NULL || height == NULL) { return; }

    GLFWmonitor* monitor = glfwGetPrimaryMonitor();
    const GLFWvidmode* mode = glfwGetVideoMode(monitor);

    unsigned int monitorWidth = mode->width;
    unsigned int monitorHeight = mode->height;

    if (width)  { *width  = monitorWidth;  }
    if (height) { *height = monitorHeight; }
}

VANILLA_EXPORT const uint16_t* VANILLA_getTextInput(uint32_t* outCount) {
    if (outCount) { *outCount = g_textInputCount; }
    return g_textInputBuffer;
}

VANILLA_EXPORT void VANILLA_getScrollOffset(double* xOffset, double* yOffset) {
    if (xOffset) { *xOffset = scrollOffsetX; }
    if (yOffset) { *yOffset = scrollOffsetY; }

    scrollOffsetX = 0.0;
    scrollOffsetY = 0.0;
}