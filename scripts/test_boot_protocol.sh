#!/usr/bin/env bash
set -Eeuo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC_BIN="${CC:-cc}"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

"$CC_BIN" -std=c11 -Wall -Wextra -Werror -pedantic -O2 \
  -I"$ROOT/include" \
  "$ROOT/kernel/boot_protocol.c" \
  "$ROOT/tests/boot_protocol_test.c" \
  -o "$TMP_DIR/boot_protocol_test"

"$TMP_DIR/boot_protocol_test"
