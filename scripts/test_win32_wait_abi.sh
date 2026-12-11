#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMP_DIR=$(mktemp -d)
trap 'rm -rf "$TMP_DIR"' EXIT HUP INT TERM

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I"$ROOT" \
    "$ROOT/tests/win32_wait_abi_test.c" -o "$TMP_DIR/win32_wait_abi_test"

# Source guards for the wait syscall's terminal-result/lifetime contract.
grep -Fq 'pros_win32_error_from_syscall' "$ROOT/include/abi/syscall.h"
grep -Fq 'result != PROSENJIT_SYSCALL_INTERNAL_BLOCK' "$ROOT/kernel/syscall.c"
grep -Fq 'result != PROSENJIT_WIN32_WAIT_TIMEOUT' "$ROOT/kernel/syscall.c"
grep -Fq 'retained-reference release failed' "$ROOT/kernel/syscall.c"
grep -Fq 'result >= count' "$ROOT/kernel/syscall.c"
"$TMP_DIR/win32_wait_abi_test"
