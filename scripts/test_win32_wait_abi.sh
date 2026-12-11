#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMP_DIR=$(mktemp -d)
trap 'rm -rf "$TMP_DIR"' EXIT HUP INT TERM

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I"$ROOT" \
    "$ROOT/tests/win32_wait_abi_test.c" -o "$TMP_DIR/win32_wait_abi_test"
"$TMP_DIR/win32_wait_abi_test"
