#!/usr/bin/env bash
set -Eeuo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC_BIN="${CC:-cc}"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

"$CC_BIN" \
  -std=c11 -Wall -Wextra -Werror -pedantic -O2 \
  -I"$ROOT/user/desktop" \
  "$ROOT/user/desktop/desktop_manager.c" \
  "$ROOT/tests/desktop_manager_test.c" \
  -o "$TMP_DIR/desktop_manager_test"

"$TMP_DIR/desktop_manager_test"

"$CC_BIN" \
  -std=c11 -Wall -Wextra -Werror -pedantic -O2 \
  -I"$ROOT/user/desktop" \
  "$ROOT/user/desktop/desktop_manager.c" \
  "$ROOT/user/desktop/dml_runtime.c" \
  "$ROOT/tests/desktop_runtime_test.c" \
  -pthread \
  -o "$TMP_DIR/desktop_runtime_test"

"$TMP_DIR/desktop_runtime_test"

"$CC_BIN" \
  -std=c11 -Wall -Wextra -Werror -pedantic -O2 \
  -I"$ROOT/user/desktop" \
  "$ROOT/user/desktop/desktop_manager.c" \
  "$ROOT/user/desktop/dml_runtime.c" \
  "$ROOT/user/desktop/dml_native_backend.c" \
  "$ROOT/tests/desktop_native_backend_test.c" \
  -o "$TMP_DIR/desktop_native_backend_test"

"$TMP_DIR/desktop_native_backend_test"

"$CC_BIN" \
  -std=c11 -Wall -Wextra -Werror -pedantic -O2 \
  -I"$ROOT/user/desktop" \
  "$ROOT/user/desktop/dml_session_control.c" \
  "$ROOT/tests/dml_session_control_test.c" \
  -o "$TMP_DIR/dml_session_control_test"

"$TMP_DIR/dml_session_control_test"

# Catalog consistency remains part of the same desktop-only CI entry point.
bash -n "$ROOT/scripts/test_desktop_catalog.sh"
bash "$ROOT/scripts/test_desktop_catalog.sh"
