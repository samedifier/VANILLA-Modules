#!/bin/bash
set -e

CORE_INCLUDE="include"
CORE_SRC="src"

EXTRA_INCLUDE="."

# ./compile.sh          -> build/vanilla_physics.so  (Linux, gcc)
# ./compile.sh windows  -> build/vanilla_physics.dll (Windows x64, cross-compiled with mingw-w64)
if [ "$1" = "windows" ]; then
    CC=${CC:-x86_64-w64-mingw32-gcc}
    CORE_OUT="build/vanilla_physics.dll"
    PIC=""
    ARCH="x86_64"
    LIBS="-lm -static-libgcc"
else
    CC=${CC:-gcc}
    CORE_OUT="build/vanilla_physics.so"
    PIC="-fPIC"
    ARCH="$(uname -m)"
    LIBS="-lm -lpthread"
fi

rm -rf build; mkdir build

# Determinism: no fast-math, no FMA contraction (same results on every x86-64 machine / thread count).
# -fno-math-errno only drops errno from sqrtf (one instruction; the result is exact either way).
# Contact solver kernels: plain C everywhere; on x86-64 also SSE2 (baseline) and AVX2 (own object built with
# -mavx2 -mno-fma, run only when the CPU reports AVX2). The module picks one at start; results are the same.
KERNEL_SRC="$CORE_SRC/phys_solve_w1.c"
KERNEL_OBJ=""
if [ "$ARCH" = "x86_64" ]; then
    KERNEL_SRC="$KERNEL_SRC $CORE_SRC/phys_solve_w4.c"
    $CC -c $PIC $CORE_SRC/phys_solve_w8.c -I$CORE_INCLUDE -I$EXTRA_INCLUDE \
        -Wall -O3 -ffp-contract=off -fno-fast-math -fno-math-errno -mavx2 -mno-fma -o build/phys_solve_w8.o
    KERNEL_OBJ="build/phys_solve_w8.o"
fi

$CC -shared $PIC \
    $CORE_SRC/main.c \
    $CORE_SRC/vanilla_physics.c \
    $CORE_SRC/phys_shape.c \
    $CORE_SRC/phys_mesh.c \
    $CORE_SRC/phys_hull.c \
    $CORE_SRC/phys_bvh.c \
    $CORE_SRC/phys_contact.c \
    $CORE_SRC/phys_jobs.c \
    $KERNEL_SRC $KERNEL_OBJ \
    -I$CORE_INCLUDE \
    -I$EXTRA_INCLUDE \
    -Wall -O3 -ffp-contract=off -fno-fast-math -fno-math-errno \
    -o $CORE_OUT \
    $LIBS

echo "done"
