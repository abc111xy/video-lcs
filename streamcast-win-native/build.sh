#!/bin/bash
# 交叉编译 Windows x64 原生客户端
set -euo pipefail
cd "$(dirname "$0")"

CXX=x86_64-w64-mingw32-g++
OUT=build
mkdir -p "$OUT"

x86_64-w64-mingw32-windres -I src -i src/app.rc -o "$OUT/app.res.o"

$CXX -std=c++17 -O2 -municode -mwindows \
  -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
  -finput-charset=UTF-8 -fexec-charset=UTF-8 \
  -Wall -Wextra -Wno-unused-parameter -Wno-cast-function-type \
  src/main.cpp src/capture.cpp src/encoder.cpp src/net.cpp src/ws_legacy.cpp src/overlay.cpp src/audio.cpp src/aacenc.cpp "$OUT/app.res.o" \
  -o "$OUT/StreamCast.exe" \
  -lwinhttp -lws2_32 -lsecur32 -lcrypt32 -lmfplat -lmfreadwrite -lmfuuid -lwindowscodecs \
  -lmmdevapi -ld3d11 -ldxgi -lole32 -loleaut32 -luuid -lcomctl32 -ldwmapi \
  -lgdi32 -luser32 -lshell32 -lshlwapi \
  -static-libgcc -static-libstdc++ -Wl,-s

echo "built: $OUT/StreamCast.exe"
