#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
CC_BIN="${CC:-cc}"

SOURCES=(
  "$ROOT/user/desktop/window_manager.c"
  "$ROOT/user/desktop/window_manager_service.c"
  "$ROOT/user/desktop/window_manager_input_bridge.c"
  "$ROOT/user/desktop/keymap.c"
  "$ROOT/user/desktop/desktop_manager.c"
  "$ROOT/user/desktop/dml_runtime.c"
  "$ROOT/tests/window_manager_service_test.c"
)

"$CC_BIN" -std=c11 -Wall -Wextra -Werror -pedantic -O2 -g \
  -fno-sanitize-recover=all -fsanitize=address,undefined \
  -I"$ROOT/include" -I"$ROOT/user/desktop" \
  "${SOURCES[@]}" -o "$OUT/window_manager_service_test_sanitized"
"$OUT/window_manager_service_test_sanitized"

"$CC_BIN" -std=c11 -Wall -Wextra -Werror -pedantic -O2 -g -fanalyzer \
  -I"$ROOT/include" -I"$ROOT/user/desktop" \
  "${SOURCES[@]}" -o "$OUT/window_manager_service_test_analyzer"
"$OUT/window_manager_service_test_analyzer"
