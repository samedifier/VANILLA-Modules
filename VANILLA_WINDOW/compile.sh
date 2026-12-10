#!/bin/bash
set -e

CORE_INCLUDE="include"
CORE_SRC="src"

EXTRA_INCLUDE="."

# ./compile.sh          -> build/vanilla_window.so  (Linux, gcc)
# ./compile.sh windows  -> build/vanilla_window.dll (Windows x64, cross-compiled with mingw-w64)

rm -rf build; mkdir build

if [ "$1" = "windows" ]; then
    CC=${CC:-x86_64-w64-mingw32-gcc}
    CORE_OUT="build/vanilla_window.dll"

    # Bundled GLFW 3.4 with its Win32 backend (the VANILLA changes only touch X11), built once into
    # glfw-build-windows/ (not removed with build/); delete glfw-build-windows/ to rebuild it.
    GLFW_BUILD="glfw-build-windows"
    if [ ! -f "$GLFW_BUILD/src/libglfw3.a" ]; then
        cmake -S external/glfw -B "$GLFW_BUILD" -DCMAKE_TOOLCHAIN_FILE="$PWD/external/mingw-w64.cmake" \
            -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DGLFW_BUILD_DOCS=OFF -DGLFW_BUILD_TESTS=OFF \
            -DGLFW_BUILD_EXAMPLES=OFF -DGLFW_BUILD_WIN32=ON > /dev/null
        cmake --build "$GLFW_BUILD" -j > /dev/null
    fi

    # Vulkan for mingw (in the same cache folder): the system's Vulkan headers (platform independent; only
    # vulkan/ and vk_video/, not all of /usr/include) and an import library for the loader vulkan-1.dll, made from the
    # core + WSI prototypes of the headers. The game ships without vulkan-1.dll: the GPU driver installs it.
    VK_DIR="$GLFW_BUILD/vulkan"
    if [ ! -f "$VK_DIR/libvulkan-1.a" ]; then
        VK_HEADERS=${VULKAN_INCLUDE:-/usr/include}
        mkdir -p "$VK_DIR/include"
        ln -sfn "$VK_HEADERS/vulkan" "$VK_DIR/include/vulkan"
        ln -sfn "$VK_HEADERS/vk_video" "$VK_DIR/include/vk_video"
        printf "LIBRARY vulkan-1.dll\nEXPORTS\n" > "$VK_DIR/vulkan-1.def"
        {
            grep -hoE "VKAPI_CALL vk[A-Za-z0-9]+" "$VK_HEADERS/vulkan/vulkan_core.h" "$VK_HEADERS/vulkan/vulkan_win32.h" \
                | awk '{print $2}' \
                | grep -E -v "[A-Z]{2,}$|^vk.*[a-z0-9][A-Z]{2,}$" ; \
            grep -hoE "VKAPI_CALL vk[A-Za-z0-9]+KHR" "$VK_HEADERS/vulkan/vulkan_core.h" "$VK_HEADERS/vulkan/vulkan_win32.h" \
                | awk '{print $2}' \
                | grep -E "Surface|Swapchain|AcquireNextImage|QueuePresent|PresentRectangles|DeviceGroupPresent|Win32"
        } | sort -u >> "$VK_DIR/vulkan-1.def"
        x86_64-w64-mingw32-dlltool -d "$VK_DIR/vulkan-1.def" -l "$VK_DIR/libvulkan-1.a" -D vulkan-1.dll
    fi

    PLATFORM_FLAGS="-I$VK_DIR/include"
    LIBS="$GLFW_BUILD/src/libglfw3.a $VK_DIR/libvulkan-1.a -lgdi32 -ldwmapi -lm -static-libgcc"
else
    CC=${CC:-gcc}
    CORE_OUT="build/vanilla_window.so"

    # Bundled, modified GLFW 3.4 (external/glfw, see VANILLA_CHANGES.md): static, position independent, X11 + Wayland.
    # Built once into glfw-build/ (not removed with build/); delete glfw-build/ to rebuild it.
    GLFW_BUILD="glfw-build"
    if [ ! -f "$GLFW_BUILD/src/libglfw3.a" ]; then
        cmake -S external/glfw -B "$GLFW_BUILD" -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
            -DBUILD_SHARED_LIBS=OFF -DGLFW_BUILD_DOCS=OFF -DGLFW_BUILD_TESTS=OFF -DGLFW_BUILD_EXAMPLES=OFF \
            -DGLFW_BUILD_X11=ON -DGLFW_BUILD_WAYLAND=ON > /dev/null
        cmake --build "$GLFW_BUILD" -j > /dev/null
    fi

    PLATFORM_FLAGS="-fPIC"
    LIBS="$GLFW_BUILD/src/libglfw3.a -lvulkan -lm -ldl -lpthread"
fi

$CC -shared $PLATFORM_FLAGS \
    $CORE_SRC/main.c \
    $CORE_SRC/vanilla_analyzer.c \
    $CORE_SRC/vanilla_window_threading.c \
    $CORE_SRC/vanilla_window_glfw.c \
    $CORE_SRC/vanilla_window_input.c \
    $CORE_SRC/vanilla_window_vulkan_instance.c \
    $CORE_SRC/vanilla_window_vulkan_surface.c \
    $CORE_SRC/vanilla_window_vulkan_device.c \
    $CORE_SRC/vanilla_window_vulkan_swapchain.c \
    $CORE_SRC/vanilla_window_vulkan_pipelinelayout.c \
    $CORE_SRC/vanilla_window_vulkan_pipeline.c \
    $CORE_SRC/vanilla_window_vulkan_postprocessing.c \
    $CORE_SRC/vanilla_window_vulkan_commandpool.c \
    $CORE_SRC/vanilla_window_vulkan_commandbuffer.c \
    $CORE_SRC/vanilla_window_vulkan_capture.c \
    $CORE_SRC/vanilla_window_profile.c \
    $CORE_SRC/vanilla_window_vulkan_corners.c \
    $CORE_SRC/vanilla_window_vulkan_freeze.c \
    $CORE_SRC/vanilla_window_vulkan_sync.c \
    $CORE_SRC/vanilla_window_vulkan_draw.c \
    $CORE_SRC/vanilla_window_vulkan_buffers.c \
    $CORE_SRC/vanilla_window_vulkan_indirect.c \
    $CORE_SRC/vanilla_window_vulkan_descriptor.c \
    $CORE_SRC/vanilla_window_vulkan_depth.c \
    $CORE_SRC/vanilla_window_vulkan_memory.c \
    $CORE_SRC/vanilla_window_vulkan_texture.c \
    $CORE_SRC/vanilla_window_vulkan_sampler.c \
    $CORE_SRC/vanilla_window_vulkan_material.c \
    $CORE_SRC/vanilla_window_vulkan_debris.c \
    $CORE_SRC/vanilla_window_debris_sdf.c \
    $CORE_SRC/vanilla_window_vulkan_compute.c \
    $CORE_SRC/vanilla_window_vulkan_lightning.c \
    $CORE_SRC/vanilla_window_vulkan_shadow.c \
    $CORE_SRC/vanilla_window_vulkan_hdr.c \
    $CORE_SRC/vanilla_window_vulkan_aa.c \
    $CORE_SRC/vanilla_window_vulkan_env.c \
    $CORE_SRC/vanilla_window_vulkan_grid.c \
    $CORE_SRC/vanilla_window_vulkan_skin.c \
    $CORE_SRC/vanilla_window_vulkan_cull.c \
    -Iexternal/glfw/include \
    -I$CORE_INCLUDE \
    -I$EXTRA_INCLUDE \
    -Wall -O3 \
    -o $CORE_OUT \
    $LIBS

echo "done"
