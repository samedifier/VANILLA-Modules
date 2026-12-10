# VANILLA PHYSICS

VANILLA PHYSICS is a deterministic physics module for VANILLA.

## Version

v1.0.1

## Platform

VANILLA PHYSICS runs on Linux and Windows (x64).

- Linux: `./compile.sh` -> `build/vanilla_physics.so`
- Windows: `./compile.sh windows` -> `build/vanilla_physics.dll`, cross-compiled on Linux with mingw-w64
  (`x86_64-w64-mingw32-gcc`). The DLL needs only system DLLs.

Results are bit-identical on Linux and Windows for any thread count (same compiler and flags; from the C library only
exactly rounded math: sqrtf, fminf, fmaxf). Game code that feeds it libm sin / cos results can still differ per platform.

## License

GPLv2 with the ANYCORE/VANILLA linking exception (the same license for ANYCORE and every VANILLA module): engine
modules, games, applications and editor extensions that load or link this library may keep their own license and
stay closed source; changes to the library itself stay under the GPL. See `LICENSE`.
