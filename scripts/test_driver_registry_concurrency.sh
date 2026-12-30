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
  "$ROOT/kernel/driver.c" \
  "$ROOT/kernel/device_broker.c" \
  "$ROOT/tests/driver_registry_concurrency_test.c" \
  -o "$TMP_DIR/driver_registry_concurrency_test"

timeout --signal=TERM --kill-after=5s 90s \
  "$TMP_DIR/driver_registry_concurrency_test"
