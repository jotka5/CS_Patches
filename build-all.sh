#!/bin/sh
# Rebuild MiniBase.asi (32-bit Windows DLL) from Linux with MinGW-w64.
#
#   sudo apt-get install g++-mingw-w64-i686 gcc-mingw-w64-i686 binutils-mingw-w64-i686
#
# Run from this directory:  ./build-all.sh
set -e
cd "$(dirname "$0")"

CC=i686-w64-mingw32-gcc
CXX=i686-w64-mingw32-g++

if [ ! -d minhook ]; then
    git clone --depth 1 https://github.com/TsudaKageyu/minhook.git
fi

mkdir -p build
$CC -c -O2 -Iminhook/include -DMINHOOK_STATIC \
    minhook/src/hook.c -o build/hook.o
$CC -c -O2 -Iminhook/include -DMINHOOK_STATIC \
    minhook/src/buffer.c -o build/buffer.o
$CC -c -O2 -Iminhook/include -DMINHOOK_STATIC \
    minhook/src/trampoline.c -o build/trampoline.o
$CC -c -O2 -Iminhook/include -DMINHOOK_STATIC \
    minhook/src/hde/hde32.c -o build/hde32.o
$CC -c -O2 -Iminhook/include -DMINHOOK_STATIC \
    minhook/src/hde/hde64.c -o build/hde64.o
i686-w64-mingw32-ar rcs build/libMinHook.a \
    build/hook.o build/buffer.o build/trampoline.o build/hde32.o build/hde64.o

make -C MiniBase -j2

echo
echo "built: $(pwd)/MiniBase/MiniBase.asi"
