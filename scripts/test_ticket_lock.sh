#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
"${CC:-gcc}" -std=c11 -DPROSENJIT_HOST_TEST -O2 -Wall -Wextra -Werror \
  -pthread -I"$ROOT/kernel/include" \
  "$ROOT/tests/ticket_lock_test.c" -o "$TMP/ticket_lock_test"
"$TMP/ticket_lock_test"
