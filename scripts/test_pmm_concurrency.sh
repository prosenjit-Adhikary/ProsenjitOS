#!/usr/bin/env bash
set -Eeuo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC_BIN="${CC:-cc}"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

"$CC_BIN" \
  -DPROSENJIT_HOST_TEST \
  -std=c11 -Wall -Wextra -Werror -pedantic -O2 -g -fno-pie -no-pie -pthread \
  -I"$ROOT/kernel/include" -I"$ROOT/include" \
  "$ROOT/kernel/memory.c" "$ROOT/tests/pmm_concurrency_test.c" \
  -o "$TMP_DIR/pmm_concurrency_test"

timeout --signal=TERM --kill-after=5s 120s \
  "$TMP_DIR/pmm_concurrency_test"
