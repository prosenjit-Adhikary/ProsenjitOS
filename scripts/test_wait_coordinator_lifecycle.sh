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

grep -Fq 'int (*claim_locked)(struct pros_wait_registration_link *link,' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'pros_wait_registration_claim_link(' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'registration_link_claim_test' "$ROOT/tests/wait_coordinator_lifecycle_test.c"
grep -Fq 'registration_partial_publish_abort_test' "$ROOT/tests/wait_coordinator_lifecycle_test.c"
grep -Fq 'registration_empty_abort_test' "$ROOT/tests/wait_coordinator_lifecycle_test.c"
grep -Fq 'arming_notification_recheck_test' "$ROOT/tests/wait_coordinator_lifecycle_test.c"
grep -Fq 'PROS_WAIT_DEFERRED_QUEUE_CAPACITY' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'exclude local IRQ preemption' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'deferred_notification_queue_contract_test' "$ROOT/tests/wait_coordinator_lifecycle_test.c"
grep -Fq 'deferred_notification_queue_concurrency_test' "$ROOT/tests/wait_coordinator_lifecycle_test.c"

grep -Fq 'pros_wait_deferred_queue_push_owned' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'deferred_notification_queue_owned_lifetime_test' "$ROOT/tests/wait_coordinator_lifecycle_test.c"
grep -Fq 'pros_wait_deferred_token_release' "$ROOT/tests/wait_coordinator_lifecycle_test.c"

grep -Fq 'pros_wait_worker_gate_prepare_park' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'pros_wait_worker_gate_signal' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'deferred_worker_gate_contract_test' "$ROOT/tests/wait_coordinator_lifecycle_test.c"
grep -Fq 'deferred_worker_gate_race_test' "$ROOT/tests/wait_coordinator_lifecycle_test.c"
grep -Fq 'pros_wait_worker_gate_stop' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'pros_wait_worker_gate_fail' "$ROOT/kernel/include/wait_completion.h"
