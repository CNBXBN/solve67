#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

mkdir -p build

echo "[1/3] Compiling resource manifest..."
windres resources/solve67_gui.rc -O coff -o build/solve67_gui.res

echo "[2/3] Building command-line solver..."
gcc -O3 -march=native -Wall -Wextra src/solve67.c -o build/solve67.exe

echo "[3/3] Building GUI solver..."
gcc -O3 -march=native -mwindows -Wall -Wextra src/solve67_gui.c build/solve67_gui.res -o build/solve67_gui.exe -lgdi32 -lcomctl32

echo "Build OK:"
echo "  build/solve67_gui.exe"
echo "  build/solve67.exe"
