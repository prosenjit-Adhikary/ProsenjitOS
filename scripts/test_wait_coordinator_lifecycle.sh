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

grep -Fq 'thread_wait_worker_is_started' "$ROOT/kernel/include/wait_worker.h"
grep -Fq 'thread_wait_worker_is_ready' "$ROOT/kernel/include/wait_worker.h"
grep -Fq 'thread_wait_worker_is_started(void)' "$ROOT/kernel/wait_worker.c"
grep -Fq 'thread_wait_worker_is_ready(void)' "$ROOT/kernel/wait_worker.c"
grep -Fq 'wait_worker_gate_accepts_work' "$ROOT/kernel/wait_worker.c"
test "$(grep -Fc 'timer_request_preemption();' "$ROOT/kernel/wait_worker.c")" -ge 3
sed -n '/int thread_wait_worker_commit_pre_retained(/,/int thread_wait_worker_submit_pre_retained(/p' "$ROOT/kernel/wait_worker.c" | grep -Fq 'timer_request_preemption();'
sed -n '/int thread_wait_worker_submit_pre_retained(/,/int thread_wait_worker_preemption_allowed(/p' "$ROOT/kernel/wait_worker.c" | grep -Fq 'timer_request_preemption();'

IPC_SOURCE="$ROOT/kernel/ipc.c"
IPC_HEADER="$ROOT/kernel/include/ipc.h"
KERNEL_SOURCE="$ROOT/kernel/kernel.c"
SYSCALL_SOURCE="$ROOT/kernel/syscall.c"
ABI_SOURCE="$ROOT/include/abi/syscall.h"
test "$(grep -c '^int ipc_channel_wait(' "$IPC_SOURCE")" -eq 1
test "$(grep -c '^static int ipc_channel_wait_coordinated(' "$IPC_SOURCE")" -eq 1
grep -Fq 'object_wait_deadline_attach(thread, deadline_ticks)' "$IPC_SOURCE"
grep -Fq 'PROSENJIT_IPC_ETIMEOUT' "$IPC_SOURCE"
grep -Fq 'ipc_channel_wait_until' "$IPC_SOURCE"
grep -Fq 'object_wait_deadline_attach' "$ROOT/kernel/include/object.h"
grep -Fq 'ipc_channel_wait_until' "$IPC_HEADER"
test "$(grep -c '^static const struct pros_wait_owner_ops ipc_coordinated_wait_ops =' "$IPC_SOURCE")" -eq 1
grep -Fq 'thread, finite_deadline ? 2u : 1u' "$IPC_SOURCE"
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
WORKER_SOURCE="$ROOT/kernel/wait_worker.c"
test "$(grep -c '^static const struct pros_wait_owner_ops event_coordinated_wait_ops =' "$EVENT_SOURCE")" -eq 1
test "$(grep -c '^int object_event_wait_block(' "$EVENT_SOURCE")" -eq 1
grep -Fq 'thread_wait_registration_begin_coordinated(' "$EVENT_SOURCE"
grep -Fq 'finite_deadline ? 2u : 1u' "$EVENT_SOURCE"
grep -Fq 'PROS_THREAD_WAIT_DEADLINE' "$EVENT_SOURCE"
grep -Fq 'deadline_wait_owner_ops' "$EVENT_SOURCE"
grep -Fq 'object_wait_deadline_service' "$EVENT_SOURCE"
grep -Fq 'object_event_wait_block_until' "$EVENT_SOURCE"
grep -Fq 'object_wait_deadline_is_due' "$EVENT_SOURCE"
grep -Fq 'object_wait_deadline_service()' "$WORKER_SOURCE"
grep -Fq 'thread_wait_worker_deadline_tick' "$ROOT/kernel/include/wait_worker.h"
grep -Fq 'object_wait_deadline_is_due()' "$WORKER_SOURCE"
grep -Fq 'pros_wait_worker_gate_signal(&wait_worker_gate)' "$WORKER_SOURCE"
grep -Fq 'thread_wait_worker_deadline_tick();' "$ROOT/kernel/timer.c"
sed -n '/int object_wait_deadline_attach(/,/static int object_event_wait_block_internal/p' "$EVENT_SOURCE" | grep -Fq 'thread_wait_registration_publish_link_with_ops('
sed -n '/static int deadline_owner_publish_locked/,/static int deadline_owner_validate_locked/p' "$EVENT_SOURCE" | grep -Fq 'object_wait_deadline_refresh_next_locked();'
grep -Fq 'deadline_due' "$WORKER_SOURCE"
grep -Fq 'finite EVENT deadline worker handoff passed' "$KERNEL_SOURCE"
grep -Fq 'if (!thread_wait_worker_is_started() || !thread_wait_worker_is_ready())' "$EVENT_SOURCE"
grep -Fq "PROSENJIT_SYS_HANDLE_WAIT = 20" "$ABI_SOURCE"
grep -Fq "PROSENJIT_WIN_WAIT_OBJECT_0" "$ABI_SOURCE"
grep -Fq "PROSENJIT_WIN_WAIT_TIMEOUT" "$ABI_SOURCE"
grep -Fq "PROS_WIN_ACCESS_SYNCHRONIZE, PROS_OBJECT_NONE" "$SYSCALL_SOURCE"
grep -Fq "(native_rights & PROSENJIT_CAP_READ) == 0u" "$SYSCALL_SOURCE"
grep -Fq "object_waitable_wait_many(wait_objects, 1u" "$SYSCALL_SOURCE"
grep -Fq "timer_win32_timeout_deadline(" "$SYSCALL_SOURCE"
grep -Fq "current->wait_api_mode = 2u" "$SYSCALL_SOURCE"

grep -Fq "PROSENJIT_SYSCALL_INTERNAL_WAIT_COMPLETE" "$SYSCALL_SOURCE"
grep -Fq "pros_wait_completion_read(" "$SYSCALL_SOURCE"
grep -Fq "regs[0] = PROSENJIT_SYS_HANDLE_WAIT;" "$SYSCALL_SOURCE"
grep -Fq "PROS_WAIT_OUTCOME_TIMED_OUT" "$SYSCALL_SOURCE"
grep -Fq "PROSENJIT_SYSCALL_INTERNAL_WAIT_COMPLETE" "$ABI_SOURCE"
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
WORKER_SOURCE="$ROOT/kernel/wait_worker.c"
test "$(grep -nF 'if (made_progress)' "$WORKER_SOURCE" | head -n1 | cut -d: -f1)" -lt "$(grep -nF 'pros_wait_worker_gate_prepare_park' "$WORKER_SOURCE" | head -n1 | cut -d: -f1)"
grep -Fq 'timer_request_preemption();' "$WORKER_SOURCE"
grep -Fq 'if (thread_schedule_preempt() == 0)' "$WORKER_SOURCE"
grep -Fq 'thread_schedule_preempt() != 0' "$ROOT/kernel/thread.c"
grep -Fq 'Keep current_thread pointing at this DEAD predecessor' "$ROOT/kernel/thread.c"
grep -Fq 'cmp dword [rdi + 20], 4' "$ROOT/kernel/context_switch.asm"
grep -Fq 'Preserve NONE so it cannot be redispatched' "$ROOT/kernel/context_switch.asm"
grep -Fq '__asm__ volatile ("sti; hlt" ::: "memory");' "$WORKER_SOURCE"
if grep -Fq '(void)thread_schedule_preempt();' "$WORKER_SOURCE"; then
  echo "Wait worker must not save a cooperative continuation before interrupt handoff" >&2
  exit 1
fi
grep -Fq 'coordinated EVENT production signal/revoke worker handoff passed' "$ROOT/kernel/kernel.c"
grep -Fq 'PROS_WAIT_DEFERRED_QUEUE_CAPACITY' "$ROOT/kernel/kernel.c"
grep -Fq 'object_revoke_all(&retry_event.object) != -1' "$ROOT/kernel/kernel.c"
grep -Fq 'retry_coordinator_state != PROS_WAIT_COORDINATOR_PENDING' "$ROOT/kernel/kernel.c"
grep -Fq 'coordinated EVENT revoke queue-saturation retry passed' "$ROOT/kernel/kernel.c"
grep -Fq 'object_event_set(&signal_retry_event) != -1' "$ROOT/kernel/kernel.c"
grep -Fq 'coordinated EVENT signal queue-saturation retry passed' "$ROOT/kernel/kernel.c"
test "$(grep -Fc 'waiters[PROS_EVENT_WAITERS_MAX]' "$EVENT_HEADER")" -eq 1

# Finite multi-EVENT waits must share the production deadline coordinator.
grep -q 'object_event_wait_many_until' "$ROOT/kernel/object.c"
grep -q 'object_event_wait_many_until' "$ROOT/kernel/kernel.c"

# Guest WaitForMultipleObjects ABI: bounded copy, synchronize access, and completion index.
grep -q 'PROSENJIT_SYS_HANDLE_WAIT_MANY = 21' "$ROOT/include/abi/syscall.h"
grep -q 'copy_from_user(&process->address_space, guest_handles' "$ROOT/kernel/syscall.c"
grep -Fq 'if (guest_handles[i] == guest_handles[j])' "$ROOT/kernel/syscall.c"
grep -q 'PROSENJIT_WIN_WAIT_OBJECT_0 +' "$ROOT/kernel/syscall.c"
grep -q 'object_waitable_wait_many(objects, count' "$ROOT/kernel/syscall.c"
# Generic HANDLE wait dispatch must resolve all three supported object owners.
grep -Fq 'case PROS_OBJECT_EVENT:' "$ROOT/kernel/object.c"
grep -Fq 'case PROS_OBJECT_PROCESS:' "$ROOT/kernel/object.c"
grep -Fq 'case PROS_OBJECT_THREAD:' "$ROOT/kernel/object.c"
grep -Fq 'process_coordinated_wait_ops()' "$ROOT/kernel/object.c"
grep -Fq 'thread_coordinated_wait_ops()' "$ROOT/kernel/object.c"
grep -Fq 'process_waitable_service()' "$ROOT/kernel/wait_worker.c"
grep -Fq 'thread_waitable_service()' "$ROOT/kernel/wait_worker.c"
grep -Fq 'object_release(objects[i])' "$ROOT/kernel/syscall.c"
! grep -Fq 'object_release(&events[i]->object)' "$ROOT/kernel/syscall.c"
grep -q 'winner_index == PROS_WAIT_WINNER_NONE ? 0u : winner_index' "$ROOT/kernel/syscall.c"
grep -q 'regs\[0\] = PROSENJIT_SYS_HANDLE_WAIT_MANY' "$ROOT/kernel/syscall.c"

# A resumed guest wait validates its winner against the original wait-set shape.
grep -Fq 'wait_api_object_count' "$ROOT/kernel/include/thread.h"
grep -Fq 'wait_api_mode == 2u' "$ROOT/kernel/syscall.c"
grep -Fq 'winner_index < current->wait_api_object_count' "$ROOT/kernel/syscall.c"
grep -Fq 'current->wait_api_object_count = count' "$ROOT/kernel/syscall.c"
grep -Fq 'current->wait_api_mode = wait_mode == PROS_WAIT_SET_ALL ? 3u : 2u' "$ROOT/kernel/syscall.c"

# CPL3 boot fixture executes the real guest wait syscalls against kernel-owned
# EVENT HANDLEs, covering reset modes, WaitAny/WaitAll, timeout, and duplicates.
grep -Fq 'static struct pros_event_object cpl3_wait_auto_event' "$ROOT/kernel/kernel.c"
grep -Fq 'object_event_init(&cpl3_wait_auto_event, 0, 1)' "$ROOT/kernel/kernel.c"
grep -Fq 'object_event_init(&cpl3_wait_manual_event, 1, 1)' "$ROOT/kernel/kernel.c"
grep -Fq 'object_event_init(&cpl3_wait_unsignaled_event, 1, 0)' "$ROOT/kernel/kernel.c"
grep -Fq 'pros_win_handle_install(' "$ROOT/kernel/kernel.c"
grep -Fq 'wait_fixture[8] = cpl3_wait_unsignaled_handle' "$ROOT/kernel/kernel.c"
grep -Fq 'wait_fixture[12] = cpl3_wait_auto_handle' "$ROOT/kernel/kernel.c"
grep -Fq 'wait_fixture[10] = cpl3_wait_auto_handle' "$ROOT/kernel/kernel.c"
grep -Fq 'WaitAll [auto-reset signaled, manual-reset unsignaled]' "$ROOT/boot/entry.asm"
grep -Fq 'mov eax, 20' "$ROOT/boot/entry.asm"
grep -Fq 'mov eax, 21' "$ROOT/boot/entry.asm"
grep -Fq 'mov rdi, 0x00007FFFFFFFFFF8' "$ROOT/boot/entry.asm"
grep -Fq 'xor edi, edi' "$ROOT/boot/entry.asm"
# CPL3 finite wait must execute the blocked syscall continuation and deadline worker.
grep -Fq 'Finite CPL3 wait must block, expire through the deadline worker' "$ROOT/boot/entry.asm"
grep -Fq 'mov rdi, [r14 + 24]' "$ROOT/boot/entry.asm"
grep -Fq 'mov esi, 100                ; 100 ms finite timeout' "$ROOT/boot/entry.asm"
grep -Fq 'mov ecx, 100                ; finite WaitAll deadline must block too' "$ROOT/boot/entry.asm"
grep -Fq 'Mixed PROCESS/EVENT WaitAny must publish both owner links' "$ROOT/boot/entry.asm"
grep -Fq 'lea rdi, [r14 + 272]        ; [current PROCESS, unsignaled EVENT]' "$ROOT/boot/entry.asm"
grep -Fq 'mov ecx, 100                ; finite WaitAny deadline' "$ROOT/boot/entry.asm"
grep -Fq 'wait_fixture[34] = cpl3_wait_process_handle' "$ROOT/kernel/kernel.c"
grep -Fq 'wait_fixture[35] = cpl3_wait_unsignaled_handle' "$ROOT/kernel/kernel.c"
grep -Fq 'wait_fixture[36] = cpl3_wait_process_handle' "$ROOT/kernel/kernel.c"
grep -Fq 'wait_fixture[37] = cpl3_wait_unsignaled_handle' "$ROOT/kernel/kernel.c"
grep -Fq 'Mixed PROCESS/EVENT WaitAll must retain and drain both owner links.' "$ROOT/boot/entry.asm"
grep -Fq 'lea rdi, [r14 + 288]        ; [current PROCESS, unsignaled EVENT]' "$ROOT/boot/entry.asm"
grep -Fq 'mov ecx, 100                ; finite mixed-owner WaitAll deadline' "$ROOT/boot/entry.asm"
grep -Fq 'cmp eax, 258' "$ROOT/boot/entry.asm"
grep -Fq 'cmp eax, 1                    ; WAIT_OBJECT_0 + winner index' "$ROOT/boot/entry.asm"


# Process/thread signaled-state queries share IRQ exclusion with public state setters.
sed -n '/^int process_set_state(/,/^uint32_t process_state(/p' "$ROOT/kernel/process.c" | grep -Fq 'process_irq_save()'
sed -n '/^int process_set_state(/,/^uint32_t process_state(/p' "$ROOT/kernel/process.c" | grep -Fq 'process_irq_restore(irq_flags)'
sed -n '/^int thread_set_state(/,/^uint32_t thread_state(/p' "$ROOT/kernel/thread.c" | grep -Fq 'thread_irq_save()'
sed -n '/^int thread_set_state(/,/^uint32_t thread_state(/p' "$ROOT/kernel/thread.c" | grep -Fq 'thread_irq_restore(irq_flags)'

# Generic PROCESS/THREAD/EVENT owner dispatch must be wired to both guest wait syscalls.
grep -Fq 'case PROS_OBJECT_PROCESS:' "$ROOT/kernel/object.c"
grep -Fq 'case PROS_OBJECT_THREAD:' "$ROOT/kernel/object.c"
grep -Fq 'process_coordinated_wait_ops()' "$ROOT/kernel/object.c"
grep -Fq 'thread_coordinated_wait_ops()' "$ROOT/kernel/object.c"
grep -Fq 'object_waitable_wait_many(wait_objects, 1u' "$ROOT/kernel/syscall.c"
grep -Fq 'PROS_OBJECT_NONE, &object' "$ROOT/kernel/syscall.c"
grep -Fq 'cpl3_wait_process_handle = pros_win_handle_install(' "$ROOT/kernel/kernel.c"
grep -Fq 'cpl3_wait_thread_handle = pros_win_handle_install(' "$ROOT/kernel/kernel.c"
grep -Fq 'wait_fixture[14] = cpl3_wait_process_handle' "$ROOT/kernel/kernel.c"
grep -Fq 'wait_fixture[16] = cpl3_wait_thread_handle' "$ROOT/kernel/kernel.c"
grep -Fq 'current PROCESS HANDLE' "$ROOT/boot/entry.asm"
grep -Fq 'current THREAD HANDLE' "$ROOT/boot/entry.asm"
grep -Fq '[PROCESS, auto-reset EVENT]' "$ROOT/boot/entry.asm"
grep -Fq '[THREAD, auto-reset EVENT]' "$ROOT/boot/entry.asm"

# The CPL3 bootstrap thread now owns one persistent self THREAD HANDLE.
# EVENT/IPC-only waits must return to that baseline; finite waits add one
# retained deadline-owner reference while blocked.
grep -Fq 'cpl3_bootstrap_thread.waitable_object.refcount != 2u' "$ROOT/kernel/kernel.c"
grep -Fq 'cpl3_bootstrap_thread.waitable_object.refcount != 3u)' "$ROOT/kernel/kernel.c"

# The mixed THREAD/EVENT array must be populated after the THREAD HANDLE exists.
sed -n '/cpl3_wait_thread_handle = pros_win_handle_install(/,/if (thread_enqueue/p' "$ROOT/kernel/kernel.c" | grep -Fq 'wait_fixture[16] = cpl3_wait_thread_handle'

# The self handles must be closed before the CPL3 process/thread reaper runs.
grep -Fq 'Release the self THREAD and PROCESS HANDLE references' "$ROOT/boot/entry.asm"
grep -Fq 'mov rdi, [r14 + 40]' "$ROOT/boot/entry.asm"
grep -Fq 'mov rdi, [r14 + 32]' "$ROOT/boot/entry.asm"

# Windows guest HANDLE close is a separate ABI from capability HANDLE close.
grep -Fq 'PROSENJIT_SYS_WIN_HANDLE_CLOSE = 22' "$ROOT/include/abi/syscall.h"
grep -Fq 'PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_WIN_HANDLE_CLOSE)' "$ROOT/include/abi/syscall.h"
grep -Fq 'case PROSENJIT_SYS_WIN_HANDLE_CLOSE:' "$ROOT/kernel/syscall.c"
grep -Fq 'pros_win_handle_close(process->windows_handles, handle)' "$ROOT/kernel/syscall.c"
grep -Fq 'mov eax, 22' "$ROOT/boot/entry.asm"
 
# IPC receive buffers must not alias the PROCESS/THREAD HANDLE fixture slots.
grep -Fq 'lea rsi, [r14 + 160]' "$ROOT/boot/entry.asm"
grep -Fq 'lea rcx, [r14 + 224]' "$ROOT/boot/entry.asm"
grep -Fq "cmp byte [r14 + 160], 'I'" "$ROOT/boot/entry.asm"
grep -Fq "cmp byte [r14 + 161], 'P'" "$ROOT/boot/entry.asm"
grep -Fq "cmp byte [r14 + 162], 'C'" "$ROOT/boot/entry.asm"

# Retained terminal PROCESS/THREAD HANDLEs survive registry reap and are
# exercised through the actual CPL3 single/multiple wait syscalls.
grep -Fq 'cpl3_wait_signaled_process_handle = pros_win_handle_install(' "$ROOT/kernel/kernel.c"
grep -Fq 'cpl3_wait_signaled_thread_handle = pros_win_handle_install(' "$ROOT/kernel/kernel.c"
grep -Fq 'process_object_is_signaled(spawn_probe) != 1' "$ROOT/kernel/kernel.c"
grep -Fq 'thread_object_is_signaled(spawn_probe_thread) != 1' "$ROOT/kernel/kernel.c"
grep -Fq 'spawn_probe->object.refcount != 2u' "$ROOT/kernel/kernel.c"
grep -Fq 'spawn_probe->thread_object_anchors != 1u' "$ROOT/kernel/kernel.c"
grep -Fq 'spawn_probe_thread->waitable_object.refcount != 1u' "$ROOT/kernel/kernel.c"
grep -Fq 'wait_fixture[18] = cpl3_wait_signaled_process_handle' "$ROOT/kernel/kernel.c"
grep -Fq 'wait_fixture[19] = cpl3_wait_signaled_thread_handle' "$ROOT/kernel/kernel.c"
grep -Fq 'wait_fixture[30] = cpl3_wait_signaled_process_handle' "$ROOT/kernel/kernel.c"
grep -Fq 'wait_fixture[31] = cpl3_wait_signaled_thread_handle' "$ROOT/kernel/kernel.c"
grep -Fq 'retained signaled PROCESS HANDLE' "$ROOT/boot/entry.asm"
grep -Fq 'retained signaled THREAD HANDLE' "$ROOT/boot/entry.asm"
grep -Fq '[unsignaled EVENT, signaled PROCESS]' "$ROOT/boot/entry.asm"
grep -Fq '[signaled PROCESS, signaled THREAD]' "$ROOT/boot/entry.asm"
grep -Fq 'retained terminal THREAD HANDLE' "$ROOT/boot/entry.asm"
grep -Fq 'retained terminal PROCESS HANDLE' "$ROOT/boot/entry.asm"
