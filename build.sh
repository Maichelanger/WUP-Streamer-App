#!/bin/sh
# Build wupscreen for Windows: libwupstream (x264 with the GamePad patch), ViGEmClient and host/app/main.cpp.
# Run it in an MSYS2 UCRT64 shell. Needs the toolchain, make, git and nasm:
#   pacman -S --needed mingw-w64-ucrt-x86_64-toolchain mingw-w64-ucrt-x86_64-nasm make git
# Output: build/host/wupscreen.exe (and build/host/libwupstream.a).
set -e
cd "$(dirname "$0")"
case "$(uname -s)" in MINGW*|MSYS*) ;; *) echo "wupscreen is for Windows: run this in an MSYS2 UCRT64 shell" >&2; exit 1;; esac
B=build/host; X=$B/x264; V=third_party/ViGEmClient; mkdir -p $B

# 1. x264, patched for the GamePad's decoder (cloned and built once; delete build/ to start over)
if [ ! -f $X/libx264.a ]; then
  if [ ! -f $X/.drh-patched ]; then                           # (a clone that stopped half way is thrown away and started again)
    rm -rf $X
    git init -q $X
    git -C $X config core.autocrlf false                      # (the sources must have Unix line endings for the patch)
    PIN=b35605ace3ddf7c1a5d67a2eb553f034aef41d55
    git -C $X fetch -q --depth 1 https://code.videolan.org/videolan/x264.git $PIN ||
      git -C $X fetch -q --depth 1 https://github.com/mirror/x264.git $PIN        # (VideoLAN's server is sometimes down)
    git -C $X checkout -q FETCH_HEAD
    tr -d '\r' < host/x264-drh-mode.patch > $B/x264-drh-mode.patch   # (Git on Windows may have given the patch CRLF line endings)
    git -C $X apply "$PWD/$B/x264-drh-mode.patch"
    touch $X/.drh-patched
  fi
  ASM=; command -v nasm >/dev/null || ASM=--disable-asm      # (without nasm x264 is slower)
  echo "building x264 (a few minutes the first time)..."
  (cd $X && ./configure --enable-static --disable-cli --disable-opencl --bit-depth=8 $ASM >/dev/null && make -j"$(nproc 2>/dev/null || echo 4)" libx264.a >/dev/null 2>&1)
fi

# 2. ViGEmClient (a git submodule)
if [ ! -f $V/src/ViGEmClient.cpp ]; then
  git submodule update --init $V 2>/dev/null || { echo "missing $V: git clone https://github.com/nefarius/ViGEmClient.git $V" >&2; exit 1; }
fi

CC=${CC:-cc}; CXX=${CXX:-c++}
$CC -O2 -Wall -I$X -c host/wupstream.c -o $B/wupstream.o
cp $X/libx264.a $B/libwupstream.a && ar rs $B/libwupstream.a $B/wupstream.o 2>/dev/null
$CXX -O2 -c -I$V/include $V/src/ViGEmClient.cpp -o $B/vigem.o

# 3. the program
$CXX -O2 -std=c++17 -Wall -Ihost -I$V/include host/app/main.cpp $B/vigem.o $B/libwupstream.a \
  -ld3d11 -ldxgi -lole32 -luuid -lsetupapi -lws2_32 -lwinmm -lpthread -lm -static -o $B/wupscreen.exe
echo "built $B/wupscreen.exe"
