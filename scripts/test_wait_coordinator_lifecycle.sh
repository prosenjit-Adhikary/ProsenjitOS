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

WAIT_HEADER="$ROOT/kernel/include/wait_completion.h"
THREAD_HEADER="$ROOT/kernel/include/thread.h"
OBJECT_SOURCE="$ROOT/kernel/object.c"
OBJECT_HEADER="$ROOT/kernel/include/object.h"
IPC_SOURCE="$ROOT/kernel/ipc.c"
PROCESS_SOURCE="$ROOT/kernel/process.c"
THREAD_SOURCE="$ROOT/kernel/thread.c"
WORKER_SOURCE="$ROOT/kernel/wait_worker.c"
KERNEL_SOURCE="$ROOT/kernel/kernel.c"

# Shared coordinator lock and bounded link accounting.
grep -Fq 'pros_wait_coordinator_lock(coordinator)' "$WAIT_HEADER"
grep -Fq 'pros_wait_coordinator_claim(' "$WAIT_HEADER"
grep -Fq 'pros_wait_registration_drain_link(' "$WAIT_HEADER"
grep -Fq 'PROS_WAIT_REGISTRATION_MAX_LINKS (PROS_WAIT_SET_MAX_OBJECTS + 1u)' "$WAIT_HEADER"
grep -Fq 'PROS_WAIT_SET_MAX_OBJECTS 64u' "$WAIT_HEADER"

# All object owners serialize through the same SMP-capable spinlock.
grep -Fq 'static volatile uint8_t object_handle_lock' "$OBJECT_SOURCE"
grep -Fq '__atomic_test_and_set(&object_handle_lock, __ATOMIC_ACQUIRE)' "$OBJECT_SOURCE"
grep -Fq '__atomic_clear(&object_handle_lock, __ATOMIC_RELEASE)' "$OBJECT_SOURCE"
grep -Fq 'int object_wait_owner_lock(void *owner, uint64_t *token)' "$OBJECT_SOURCE"
grep -Fq 'object_wait_owner_lock(thread, &token)' "$THREAD_SOURCE"
grep -Fq 'object_wait_owner_lock(process, &wait_lock_token)' "$PROCESS_SOURCE"

# Production EVENT/PROCESS/THREAD mixed wait-set adapters.
grep -Fq 'int object_wait_set_block_internal(' "$OBJECT_SOURCE"
grep -Fq 'object_process_coordinated_wait_ops' "$OBJECT_SOURCE"
grep -Fq 'object_thread_coordinated_wait_ops' "$OBJECT_SOURCE"
grep -Fq 'object_event_coordinated_wait_ops' "$OBJECT_SOURCE"
grep -Fq 'PROCESS and THREAD owner adapters share one atomic WaitAll lock domain.' "$OBJECT_SOURCE"
grep -Fq 'PROCESS WaitAny must preserve the link' "$OBJECT_SOURCE"
grep -Fq 'object_wait_set_block_internal(' "$OBJECT_HEADER"

# Deadline links are owned, bounded, and serviced by the deferred worker.
grep -Fq 'thread_wait_worker_deadline_publish' "$WORKER_SOURCE"
grep -Fq 'wait_worker_expire_due_deadline' "$WORKER_SOURCE"
grep -Fq 'PROS_THREAD_WAIT_TIMEOUT' "$THREAD_HEADER"
grep -Fq 'wait_deadline_queue_consistent_locked' "$WORKER_SOURCE"
grep -Fq 'thread_wait_worker_deadline_publish' "$OBJECT_SOURCE"
grep -Fq 'thread_wait_worker_deadline_publish' "$IPC_SOURCE"

# Do not introduce a second IPC waiter queue or duplicate EVENT waiter array.
if grep -Fq 'ipc_coordinated_waiters' "$IPC_SOURCE"; then
  echo "Duplicate IPC coordinated waiter queue detected" >&2
  exit 1
fi
test "$(grep -Fc 'waiters[PROS_EVENT_WAITERS_MAX]' "$OBJECT_HEADER")" -eq 1
grep -Fq 'ipc_coordinated_wait_ops' "$IPC_SOURCE"
grep -Fq 'event_coordinated_wait_ops' "$OBJECT_SOURCE"

# Boot regressions prove the mixed-owner winner and timeout cleanup paths.
grep -Fq 'coordinated EVENT timeout/deadline worker handoff passed' "$KERNEL_SOURCE" || \
  grep -Fq 'coordinated timeout/deadline worker handoff passed' "$KERNEL_SOURCE"
grep -Fq 'coordinated EVENT WaitAny winner-index handoff passed' "$KERNEL_SOURCE"
grep -Fq 'kernel_mixed_owner_waitset_selftest' "$KERNEL_SOURCE"
grep -Fq 'mixed EVENT/PROCESS/THREAD immediate WaitAny/WaitAll regressions passed' "$KERNEL_SOURCE"
grep -Fq 'WaitAll atomic auto-reset regression' "$KERNEL_SOURCE"
grep -Fq 'WaitAll manual-reset regression' "$KERNEL_SOURCE"

echo "wait coordinator production integration/source contracts: PASS"
