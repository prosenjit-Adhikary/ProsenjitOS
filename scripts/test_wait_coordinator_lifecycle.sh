#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
CC="${CC:-cc}"
"$CC" -std=c11 -O2 -Wall -Wextra -Werror -pthread \
  -I"$ROOT/kernel/include" \
  "$ROOT/tests/wait_coordinator_lifecycle_test.c" \
  -o "$TMP/wait-coordinator-lifecycle-test"
"$TMP/wait-coordinator-lifecycle-test"
