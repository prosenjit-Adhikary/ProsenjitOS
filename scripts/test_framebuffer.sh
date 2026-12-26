#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/build"
mkdir -p "$BUILD"

gcc -std=c11 -Wall -Wextra -Werror -pedantic \
    -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/framebuffer_blit.c" "$ROOT/tests/framebuffer_test.c" \
    -o "$BUILD/framebuffer_test"

gcc -std=c11 -Wall -Wextra -Werror -pedantic \
    -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/display.c" "$ROOT/kernel/framebuffer.c" \
    "$ROOT/kernel/framebuffer_blit.c" "$ROOT/tests/framebuffer_driver_test.c" \
    -o "$BUILD/framebuffer_driver_test"
"$BUILD/framebuffer_driver_test"
"$BUILD/framebuffer_test"
