# GLFW 3.4 — modified copy for VANILLA WINDOW

Source: https://github.com/glfw/glfw/releases/download/3.4/glfw-3.4.zip
(sha256 b5ec004b2712fd08e8861dc271428f048775200a2df719ccf575143ba749a3e9). License: zlib/libpng (LICENSE.md, unchanged).
docs/, examples/ and tests/ are left out, and so are the deps/ files only they use (glad, nuklear, getopt, linmath,
tinycthread, stb_image_write) and the unused CMake toolchain files (i686 / clang mingw, the in-tree x86_64 one:
../mingw-w64.cmake is used instead) and CMake/Info.plist.in (macOS).

This is an ALTERED version of GLFW, not the original:
- src/x11_window.c (_glfwCreateWindowX11): with GLFW_TRANSPARENT_FRAMEBUFFER and GLFW_NO_API (Vulkan) the window
  gets a 32-bit ARGB TrueColor visual when the X server has one. Upstream only picks such a visual for GLX / EGL
  windows, so Vulkan windows could never be transparent on X11. Used for rounded window corners
  (VANILLA_setWindowCornerRadius).

Built as a static library by ../../compile.sh (into ../../glfw-build/, kept between builds).

Windows: the same source with its Win32 backend, built by `../../compile.sh windows` into `../../glfw-build-windows/`
(the change above is X11-only).
