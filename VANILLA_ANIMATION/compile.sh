#!/bin/bash
set -e

CORE_INCLUDE="include"
CORE_SRC="src"

EXTRA_INCLUDE="."

# ./compile.sh          -> build/vanilla_animation.so  (Linux, gcc)
# ./compile.sh windows  -> build/vanilla_animation.dll (Windows x64, cross-compiled with mingw-w64)
if [ "$1" = "windows" ]; then
    CC=${CC:-x86_64-w64-mingw32-gcc}
    CORE_OUT="build/vanilla_animation.dll"
    PIC=""
    LIBS="-lm -static-libgcc"
else
    CC=${CC:-gcc}
    CORE_OUT="build/vanilla_animation.so"
    PIC="-fPIC"
    LIBS="-lm"
fi

rm -rf build; mkdir build

$CC -shared $PIC \
    $CORE_SRC/main.c \
    $CORE_SRC/vanilla_animation.c \
    -I$CORE_INCLUDE \
    -I$EXTRA_INCLUDE \
    -Wall -O3 \
    -o $CORE_OUT \
    $LIBS

echo "done"