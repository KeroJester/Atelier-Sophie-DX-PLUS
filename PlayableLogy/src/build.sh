#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
GAME_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"

echo "[Build] Compiling dinput8.dll..."
x86_64-w64-mingw32-g++ -shared -O2 -Wall -Wextra -std=c++17 \
    -static -static-libgcc -static-libstdc++ -Wl,--enable-stdcall-fixup \
    "$SCRIPT_DIR/dinput8_loader.cpp" "$SCRIPT_DIR/dinput8.def" \
    -o "$GAME_ROOT/dinput8.dll"

echo "[Build] Compiling Mods/PlayableLogy.dll..."
x86_64-w64-mingw32-g++ -shared -O2 -Wall -Wextra -std=c++17 \
    -static -static-libgcc -static-libstdc++ \
    "$SCRIPT_DIR/PlayableLogy.cpp" \
    -o "$GAME_ROOT/Mods/PlayableLogy.dll"

echo "[Build] Done!"
ls -lh "$GAME_ROOT/dinput8.dll" "$GAME_ROOT/Mods/PlayableLogy.dll"
