#!/usr/bin/env bash
set -Eeuo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC_BIN="${CC:-cc}"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT
COMMON=(
  "$ROOT/user/apps/paint/paint_core.c"
  "$ROOT/user/apps/paint/paint_frontend.c"
  "$ROOT/user/apps/paint/paint_app.c"
)
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -pedantic -O2 \
  "${COMMON[@]}" "$ROOT/tests/paint_core_test.c" -o "$TMP_DIR/paint_core_test"
(cd "$TMP_DIR" && ./paint_core_test)
"$CC_BIN" -std=c11 -Wall -Wextra -Werror -pedantic -O2 \
  "${COMMON[@]}" "$ROOT/user/apps/paint/paint_ui.c" \
  "$ROOT/tests/paint_ui_test.c" -o "$TMP_DIR/paint_ui_test"
(cd "$TMP_DIR" && ./paint_ui_test)

"$CC_BIN" -std=c11 -Wall -Wextra -Werror -pedantic -O2 \
  "${COMMON[@]}" "$ROOT/user/apps/paint/paint_ui.c" \
  "$ROOT/tests/paint_app_test.c" -o "$TMP_DIR/paint_app_test"
(cd "$TMP_DIR" && ./paint_app_test)
