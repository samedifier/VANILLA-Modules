# VANILLA ANIMATION

VANILLA ANIMATION is an animation module for VANILLA.

## Version

v1.0.0

## Platform

VANILLA ANIMATION runs on Linux and Windows (x64).

- Linux: `./compile.sh` -> `build/vanilla_animation.so`
- Windows: `./compile.sh windows` -> `build/vanilla_animation.dll`, cross-compiled on Linux with mingw-w64
  (`x86_64-w64-mingw32-gcc`). The DLL needs only system DLLs.

## License

GPLv2 with the ANYCORE/VANILLA linking exception (the same license for ANYCORE and every VANILLA module): engine
modules, games, applications and editor extensions that load or link this library may keep their own license and
stay closed source; changes to the library itself stay under the GPL. See `LICENSE`.
