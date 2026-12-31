#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

CXX="${CXX:-x86_64-w64-mingw32-g++}"
mkdir -p dist

"$CXX" -std=c++20 -O2 -Wall -Wextra -Wno-cast-function-type \
    -shared -static -static-libgcc -static-libstdc++ -Wl,--no-insert-timestamp \
    -I src src/dllmain.cpp \
    -o dist/winhttp.dll \
    -ld3d11 -ldxgi -luser32

echo "Built dist/winhttp.dll"
