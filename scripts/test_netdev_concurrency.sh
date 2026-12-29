#!/usr/bin/env bash
set -Eeuo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC_BIN="${CC:-gcc}"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

"$CC_BIN" \
  -DPROSENJIT_HOST_TEST \
  -std=c11 -Wall -Wextra -Werror -pedantic -O2 -g -pthread \
  -I"$ROOT/kernel/include" \
  "$ROOT/kernel/netdev.c" \
  "$ROOT/tests/netdev_concurrency_test.c" \
  -o "$TMP_DIR/netdev_concurrency_test"

timeout --signal=TERM --kill-after=5s 90s "$TMP_DIR/netdev_concurrency_test"
