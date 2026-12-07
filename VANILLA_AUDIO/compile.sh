#!/bin/bash
set -e

CORE_INCLUDE="include"
CORE_SRC="src"

EXTRA_INCLUDE="."

CORE_OUT="build/vanilla_audio.so"

CC=gcc

rm -rf build; mkdir build

$CC -shared -fPIC \
    $CORE_SRC/main.c \
    $CORE_SRC/vanilla_audio.c \
    $CORE_SRC/audio_device.c \
    $CORE_SRC/audio_reverb.c \
    -I$CORE_INCLUDE \
    -I$EXTRA_INCLUDE \
    -I/usr/include/opus \
    -Wall -O3 \
    -o $CORE_OUT \
    -lm -lpthread -ldl -lopus

echo "done"
