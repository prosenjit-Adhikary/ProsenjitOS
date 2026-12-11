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
grep -Fq 'wait_set_concurrent_signal_test' "$ROOT/tests/wait_coordinator_lifecycle_test.c"
grep -Fq 'wait_set_finish_signal_race_test' "$ROOT/tests/wait_coordinator_lifecycle_test.c"

# A failed enqueue must leave the syscall continuation untouched; a successful
# wake must publish the one-shot re-entry marker only after frame repair.
grep -Fq 'probe.wait_resume_pending != 0u' "$ROOT/kernel/thread.c"
grep -Fq 'probe.wait_resume_pending != 1u' "$ROOT/kernel/thread.c"
grep -Fq '__atomic_store_n(&thread->wait_resume_pending, 1u, __ATOMIC_RELEASE)' "$ROOT/kernel/thread.c"
grep -Fq 'WAIT_SET_CONCURRENCY_ROUNDS' "$ROOT/tests/wait_coordinator_lifecycle_test.c"
grep -Fq 'pros_wait_worker_gate_stop' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'pros_wait_worker_gate_fail' "$ROOT/kernel/include/wait_completion.h"

grep -Fq 'thread_wait_worker_is_started' "$ROOT/kernel/include/wait_worker.h"
grep -Fq 'thread_wait_worker_is_ready' "$ROOT/kernel/include/wait_worker.h"
grep -Fq 'thread_wait_worker_is_started(void)' "$ROOT/kernel/wait_worker.c"
grep -Fq 'thread_wait_worker_is_ready(void)' "$ROOT/kernel/wait_worker.c"

IPC_SOURCE="$ROOT/kernel/ipc.c"
IPC_HEADER="$ROOT/kernel/include/ipc.h"
KERNEL_SOURCE="$ROOT/kernel/kernel.c"
test "$(grep -c '^int ipc_channel_wait(' "$IPC_SOURCE")" -eq 1
test "$(grep -c '^static int ipc_channel_wait_coordinated(' "$IPC_SOURCE")" -eq 1
test "$(grep -c '^static const struct pros_wait_owner_ops ipc_coordinated_wait_ops =' "$IPC_SOURCE")" -eq 1
grep -Fq 'thread_wait_registration_begin_coordinated(thread, 1u)' "$IPC_SOURCE"
grep -Fq 'thread_wait_registration_publish_link_with_ops(' "$IPC_SOURCE"
grep -Fq 'thread_wait_registration_arm_and_block_coordinated(thread)' "$IPC_SOURCE"
grep -Fq 'ipc_coordinated_notify_locked(' "$IPC_SOURCE"
grep -Fq 'ipc_commit_notice(&notice)' "$IPC_SOURCE"
grep -Fq 'int commit_rc = ipc_commit_notices(notices, notice_count);' "$IPC_SOURCE"
grep -Fq 'channel->tail = (channel->tail + PROSENJIT_IPC_CAPACITY - 1u)' "$IPC_SOURCE"
grep -Fq 'if (!thread_wait_worker_is_started())' "$IPC_SOURCE"
grep -Fq 'if (!thread_wait_worker_is_ready())' "$IPC_SOURCE"
grep -Fq 'thread_wait_worker_start() != 0' "$KERNEL_SOURCE"
if grep -Fq 'ipc_coordinated_waiters' "$IPC_SOURCE"; then
  echo "Duplicate IPC coordinated waiter queue detected" >&2
  exit 1
fi
test "$(grep -c 'waiters\[PROSENJIT_IPC_CAPACITY\]' "$IPC_HEADER")" -eq 1

EVENT_SOURCE="$ROOT/kernel/object.c"
EVENT_HEADER="$ROOT/kernel/include/object.h"
test "$(grep -c '^static const struct pros_wait_owner_ops event_coordinated_wait_ops =' "$EVENT_SOURCE")" -eq 1
test "$(grep -c '^int object_event_wait_block(' "$EVENT_SOURCE")" -eq 1
grep -Fq 'thread_wait_registration_begin_coordinated(thread, 1u)' "$EVENT_SOURCE"
grep -Fq 'if (!thread_wait_worker_is_started() || !thread_wait_worker_is_ready())' "$EVENT_SOURCE"
grep -Fq '&event_coordinated_wait_ops, &release' "$EVENT_SOURCE"
grep -Fq 'thread_wait_registration_arm_and_block_coordinated(thread)' "$EVENT_SOURCE"
grep -Fq 'event_wake_coordinated_locked(event, notices, &notice_count)' "$EVENT_SOURCE"
grep -Fq 'event_coordinated_post_detach' "$EVENT_SOURCE"
grep -Fq 'static struct pros_event_object mixed_event' "$EVENT_SOURCE"
grep -Fq 'PROS_WAIT_OUTCOME_CANCELLED, PROS_WAIT_WINNER_NONE) != 1' "$EVENT_SOURCE"
grep -Fq 'mixed_legacy_waiter.state != PROS_THREAD_READY' "$EVENT_SOURCE"
grep -Fq 'int retry_event_revoke' "$EVENT_SOURCE"
grep -Fq 'thread_wait_deferred_release(notice->thread)' "$EVENT_SOURCE"
grep -Fq 'static int event_cancel_reservation(' "$EVENT_SOURCE"
grep -Fq 'while (rc == -4)' "$EVENT_SOURCE"
grep -Fq '(void)event_cancel_reservation(&notice->reservation)' "$EVENT_SOURCE"
grep -Fq 'thread_wait_deferred_retain_locked(thread)' "$EVENT_SOURCE"
grep -Fq 'thread_wait_deferred_release_locked(thread)' "$EVENT_SOURCE"
test "$(grep -nF 'if (thread_wait_deferred_retain_locked(thread) != 0)' "$EVENT_SOURCE" | head -n1 | cut -d: -f1)" -lt "$(grep -nF 'int claimed = event_coordinated_claim_locked(link, outcome)' "$EVENT_SOURCE" | head -n1 | cut -d: -f1)"
grep -Fq 'object_release_locked_nonfinalizing(&thread->waitable_object)' "$ROOT/kernel/thread.c"
grep -Fq 'int thread_wait_deferred_release_locked(void *thread);' "$ROOT/kernel/include/thread.h"
grep -Fq 'kernel_event_worker_handoff_selftest' "$ROOT/kernel/kernel.c"
grep -Fq 'kernel_ipc_worker_handoff_selftest' "$ROOT/kernel/kernel.c"
grep -Fq 'coordinated IPC production signal/revoke worker handoff passed' "$ROOT/kernel/kernel.c"
grep -Fq 'coordinated IPC send/revoke queue-saturation retry passed' "$ROOT/kernel/kernel.c"
grep -Fq 'thread_wait_worker_deadline_publish' "$ROOT/kernel/wait_worker.c"
grep -Fq 'wait_worker_expire_due_deadline' "$ROOT/kernel/wait_worker.c"
grep -Fq 'PROS_THREAD_WAIT_TIMEOUT' "$ROOT/kernel/include/thread.h"
grep -Fq 'thread_wait_worker_deadline_publish' "$ROOT/kernel/include/wait_worker.h"
grep -Fq 'ipc_channel_wait_until' "$ROOT/kernel/ipc.c"
grep -Fq 'object_event_wait_block_until' "$ROOT/kernel/object.c"
grep -Fq 'object_event_wait_any_block' "$ROOT/kernel/object.c"
grep -Fq 'winner_index < coordinator->expected_links' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'coordinated EVENT WaitAny winner-index handoff passed' "$ROOT/kernel/kernel.c"
test "$(grep -c '^int object_event_wait_any_block(' "$ROOT/kernel/object.c")" -eq 1
grep -Fq 'coordinated timeout/deadline worker handoff passed' "$ROOT/kernel/kernel.c"
grep -Fq 'coordinated IPC immediate timeout registration passed' "$ROOT/kernel/kernel.c"
grep -Fq 'wait_deadline_active != 0u' "$ROOT/kernel/thread.c"
grep -Fq 'timeout_links != thread->wait_deadline_active' "$ROOT/kernel/thread.c"
grep -Fq 'wait_deadline_queue_consistent_locked' "$ROOT/kernel/wait_worker.c"
grep -Fq 'wait_deadline_count' "$ROOT/kernel/wait_worker.c"
grep -Fq 'deadline_tick == UINT64_MAX' "$ROOT/kernel/wait_worker.c"
grep -Fq '__atomic_load_n(&wait_deadline_count, __ATOMIC_ACQUIRE) != 0u' "$ROOT/kernel/wait_worker.c"
test "$(grep -c '^int thread_wait_worker_deadline_publish(' "$ROOT/kernel/wait_worker.c")" -eq 1
test "$(grep -c '^int ipc_channel_wait_until(' "$ROOT/kernel/ipc.c")" -eq 1
test "$(grep -c '^int object_event_wait_block_until(' "$ROOT/kernel/object.c")" -eq 1
test "$(grep -c 'static struct wait_deadline_queue wait_deadline_queue;' "$ROOT/kernel/wait_worker.c")" -eq 1
grep -Fq 'ipc_channel_wait(&signal_channel, &cpl3_bootstrap_thread)' "$ROOT/kernel/kernel.c"
grep -Fq 'ipc_channel_send(&retry_send_channel, payload,' "$ROOT/kernel/kernel.c"
grep -Fq 'sizeof(payload)) != PROSENJIT_IPC_EBUSY' "$ROOT/kernel/kernel.c"
grep -Fq 'ipc_channel_revoke(&retry_revoke_channel) != PROSENJIT_IPC_EBUSY' "$ROOT/kernel/kernel.c"
WORKER_SOURCE="$ROOT/kernel/wait_worker.c"
test "$(grep -nF 'if (made_progress)' "$WORKER_SOURCE" | head -n1 | cut -d: -f1)" -lt "$(grep -nF 'pros_wait_worker_gate_prepare_park' "$WORKER_SOURCE" | head -n1 | cut -d: -f1)"
grep -Fq '(void)thread_schedule_preempt();' "$WORKER_SOURCE"
grep -Fq 'coordinated EVENT production signal/revoke worker handoff passed' "$ROOT/kernel/kernel.c"
grep -Fq 'PROS_WAIT_DEFERRED_QUEUE_CAPACITY' "$ROOT/kernel/kernel.c"
grep -Fq 'object_revoke_all(&retry_event.object) != -1' "$ROOT/kernel/kernel.c"
grep -Fq 'retry_coordinator_state != PROS_WAIT_COORDINATOR_PENDING' "$ROOT/kernel/kernel.c"
grep -Fq 'coordinated EVENT revoke queue-saturation retry passed' "$ROOT/kernel/kernel.c"
grep -Fq 'object_event_set(&signal_retry_event) != -1' "$ROOT/kernel/kernel.c"
grep -Fq 'coordinated EVENT signal queue-saturation retry passed' "$ROOT/kernel/kernel.c"
test "$(grep -Fc 'waiters[PROS_EVENT_WAITERS_MAX]' "$EVENT_HEADER")" -eq 1

# Production WaitAll registration metadata and EVENT integration guards.
grep -Fq 'pros_wait_registration_set_wait_set' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'registration->coordinator.expected_links < object_count' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'registration->coordinator.expected_links > object_count + 1u' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'registration->coordinator.expected_links >' "$ROOT/kernel/include/wait_completion.h"
grep -Fq 'registration_wait_mode_test' "$ROOT/tests/wait_coordinator_lifecycle_test.c"
grep -Fq 'event_coordinated_claim_all_locked' "$EVENT_SOURCE"
grep -Fq 'object_event_wait_all_block_until' "$EVENT_SOURCE"
grep -Fq 'object_event_wait_all_block_until' "$EVENT_HEADER"
grep -Fq 'WaitAll atomic auto-reset regression' "$KERNEL_SOURCE"
grep -Fq 'WaitAll manual-reset regression' "$KERNEL_SOURCE"
grep -Fq 'WaitAll immediate/duplicate validation regression' "$KERNEL_SOURCE"
grep -Fq 'WaitAll revoke/auto-reset rollback regression' "$KERNEL_SOURCE"


# A terminated kernel entry must hand off only through the cooperative
# scheduler, then leave an interruptible bootstrap idle path for IRET waiters.
grep -Fq 'if (thread_schedule_preempt() == 0)' "$ROOT/kernel/thread.c"
grep -Fq 'thread_schedule_preempt() switches stacks and does not return on' "$ROOT/kernel/thread.c"
grep -Fq 'current_thread = 0;' "$ROOT/kernel/thread.c"
grep -Fq 'for (;;) __asm__ volatile ("sti; hlt" ::: "memory");' "$ROOT/kernel/thread.c"
