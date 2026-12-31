#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

gcc -std=c11 -Wall -Wextra -Werror -pedantic -O2 -g \
    -fno-sanitize-recover=all -I"$ROOT/include" -I"$ROOT/user/desktop" \
    -fsanitize=address,undefined \
    "$ROOT/user/desktop/window_manager.c" \
    "$ROOT/tests/window_manager_test.c" \
    -o "$OUT/wm_test_sanitized"
"$OUT/wm_test_sanitized"

gcc -std=c11 -Wall -Wextra -Werror -pedantic -O2 -g \
    -I"$ROOT/include" -I"$ROOT/user/desktop" -fanalyzer \
    "$ROOT/user/desktop/window_manager.c" \
    "$ROOT/tests/window_manager_test.c" \
    -o "$OUT/wm_test_analyzer"
"$OUT/wm_test_analyzer"
