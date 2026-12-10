#!/bin/bash
set -e

# ./compile.sh          -> build/vanilla_audio.so  (Linux, gcc, system libopus)
# ./compile.sh windows  -> build/vanilla_audio.dll (Windows x64, mingw-w64; bundled libopus linked statically)

CORE_INCLUDE="include"
CORE_SRC="src"

EXTRA_INCLUDE="."

if [ "$1" = "windows" ]; then
    CC=${CC:-x86_64-w64-mingw32-gcc}
    CORE_OUT="build/vanilla_audio.dll"
    # Bundled libopus 1.5.2 (external/opus, see VANILLA_CHANGES.md), built once into opus-build-windows/
    # (not removed with build/); delete opus-build-windows/ to rebuild it.
    OPUS_BUILD="opus-build-windows"
    if [ ! -f "$OPUS_BUILD/libopus.a" ]; then
        cmake -S external/opus -B "$OPUS_BUILD" -DCMAKE_TOOLCHAIN_FILE="$PWD/external/mingw-w64.cmake" \
            -DCMAKE_BUILD_TYPE=Release -DOPUS_BUILD_SHARED_LIBRARY=OFF -DOPUS_BUILD_TESTING=OFF \
            -DOPUS_BUILD_PROGRAMS=OFF -DOPUS_STACK_PROTECTOR=OFF -DOPUS_FORTIFY_SOURCE=OFF > /dev/null
        cmake --build "$OPUS_BUILD" -j > /dev/null
    fi
    PLATFORM_FLAGS="-Iexternal/opus/include"
    LIBS="$OPUS_BUILD/libopus.a -lm -static-libgcc"
else
    CC=${CC:-gcc}
    CORE_OUT="build/vanilla_audio.so"
    PLATFORM_FLAGS="-fPIC -I/usr/include/opus"
    LIBS="-lm -lpthread -ldl -lopus"
fi

rm -rf build; mkdir build

$CC -shared \
    $CORE_SRC/main.c \
    $CORE_SRC/vanilla_audio.c \
    $CORE_SRC/audio_device.c \
    $CORE_SRC/audio_reverb.c \
    -I$CORE_INCLUDE \
    -I$EXTRA_INCLUDE \
    $PLATFORM_FLAGS \
    -Wall -O3 \
    -o $CORE_OUT \
    $LIBS

echo "done"
