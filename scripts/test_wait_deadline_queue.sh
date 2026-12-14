#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
cc -std=c11 -O2 -Wall -Wextra -Werror -I"$ROOT/kernel/include" \
  "$ROOT/tests/wait_deadline_queue_test.c" -o "$TMP/wait-deadline-queue-test"
"$TMP/wait-deadline-queue-test"
grep -Fq 'PROS_WAIT_DEADLINE_QUEUE_CAPACITY 128u' "$ROOT/kernel/include/wait_deadline_queue.h"
grep -Fq 'pros_wait_deadline_queue_remove(' "$ROOT/kernel/include/wait_deadline_queue.h"
grep -Fq 'pros_wait_deadline_queue_pop_due(' "$ROOT/kernel/include/wait_deadline_queue.h"
grep -Fq 'timer_dispatch() must NOT call these helpers' "$ROOT/kernel/include/wait_deadline_queue.h"
