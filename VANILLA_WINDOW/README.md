# VANILLA WINDOW

VANILLA WINDOW is a rendering module for VANILLA

## Version

v1.2.2

## Platform

VANILLA WINDOW runs on Linux and Windows (x64).

- Linux: `./compile.sh` -> `build/vanilla_window.so`
- Windows: `./compile.sh windows` -> `build/vanilla_window.dll`, cross-compiled on Linux with mingw-w64
  (`x86_64-w64-mingw32-gcc`, CMake for the bundled libraries). The DLL needs only system DLLs.

The Windows build uses the bundled GLFW with its Win32 backend and links against the Vulkan loader `vulkan-1.dll`
(installed with the GPU driver); the import library is made from the system's Vulkan headers at build time.
GLFW 3.4 (`external/glfw`, modified, zlib/libpng license, see `external/glfw/LICENSE.md` and
`external/glfw/VANILLA_CHANGES.md`) is linked statically on both platforms.
On Windows 11 rounded corners and the window border come from DWM.

## License

GPLv2 with the ANYCORE/VANILLA linking exception (the same license for ANYCORE and every VANILLA module): engine
modules, games, applications and editor extensions that load or link this library may keep their own license and
stay closed source; changes to the library itself stay under the GPL. See `LICENSE`.
