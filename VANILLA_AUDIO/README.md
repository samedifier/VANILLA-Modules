# VANILLA AUDIO

VANILLA AUDIO is an audio module for VANILLA. It runs as an INDEPENDENT ANYCORE module: mixing happens on
its own thread, not tied to the frame.

## Version

v1.0.0

## Platform

VANILLA AUDIO runs on Linux and Windows (x64).

- Linux: `./compile.sh` -> `build/vanilla_audio.so`
- Windows: `./compile.sh windows` -> `build/vanilla_audio.dll`, cross-compiled on Linux with mingw-w64
  (`x86_64-w64-mingw32-gcc`, CMake for the bundled libraries). The DLL needs only system DLLs.

Output: PulseAudio / PipeWire, ALSA or JACK on Linux, WASAPI on Windows. The Windows build links the bundled libopus
1.5.2 (`external/opus`, BSD-3-Clause, see `external/opus/VANILLA_CHANGES.md`) statically. Device output uses
miniaudio 0.11.26 (`include/miniaudio.h`, public domain or MIT-0, license at the end of the file).

## License

GPLv2 with the ANYCORE/VANILLA linking exception (the same license for ANYCORE and every VANILLA module): engine
modules, games, applications and editor extensions that load or link this library may keep their own license and
stay closed source; changes to the library itself stay under the GPL. See `LICENSE`.

## 3D

Listener modes: `VANILLA_AUDIO_LISTENER_PAN` (default: equal-power pan, behind-the-head muffling) and
`VANILLA_AUDIO_LISTENER_HRTF` (binaural, headphones). Both: distance attenuation, air low-pass, doppler.
Per voice opt-outs: `VANILLA_AUDIO_PLAY_NO_DOPPLER`, `_NO_FILTER`, `_NO_HRTF`.

## Third-party data

`include/hrtf_kemar.h` is generated from the MIT KEMAR "compact" HRTF set:

> Bill Gardner and Keith Martin, "HRTF Measurements of a KEMAR Dummy-Head Microphone", MIT Media Lab Perceptual
> Computing Technical Report #280, May 1994. Copyright 1994 by the MIT Media Laboratory.
> "It is provided free with no restrictions on use, provided the authors are cited when the data is used in any
> research or commercial application." — https://sound.media.mit.edu/resources/KEMAR.html

Games that ship this module must keep this citation (e.g. in their credits / third-party notices).

## Buses

`PlayDesc.bus`: `VANILLA_AUDIO_BUS_SFX` (default), `_MUSIC`, `_UI`, `_VOICE`, 4..7 free. `setBusVolume`, `setBusPaused`
(voices freeze and resume where they were), `stopBus`, `setMasterVolume`. All changes are ramped over one block.
