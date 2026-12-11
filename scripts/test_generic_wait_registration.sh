#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
THREAD_H="$ROOT/kernel/include/thread.h"
THREAD_C="$ROOT/kernel/thread.c"
KERNEL_C="$ROOT/kernel/kernel.c"
TIMER_C="$ROOT/kernel/timer.c"

grep -Fq '#define PROS_THREAD_WAIT_OBJECTS_MAX 4u' "$THREAD_H"
grep -Fq 'enum pros_wait_mode' "$THREAD_H"
grep -Fq 'struct pros_wait_registration_entry' "$THREAD_H"
grep -Fq 'static int thread_wait_registration_multi_valid(' "$THREAD_C"
grep -Fq 'struct pros_wait_registration wait_registration;' "$THREAD_H"
grep -Fq 'ipc_exit_thread.wait_registration.entries[0].object' "$KERNEL_C"
grep -Fq 'ipc_exit_thread.wait_registration.entry_count = 1u' "$KERNEL_C"
grep -Fq 'ipc_exit_thread.wait_registration.entries[0].owns_reference = 1u' "$KERNEL_C"

reset_fn="$(sed -n '/^static void thread_wait_registration_reset(/,/^}/p' "$THREAD_C")"
grep -Fq 'entries[i].object = 0' <<<"$reset_fn"
grep -Fq 'entry_count = 0u' <<<"$reset_fn"
grep -Fq 'winner_index = UINT32_MAX' <<<"$reset_fn"
if grep -Fq 'thread_wait_registration_reset(thread);' <<<"$reset_fn"; then
    echo "wait registration reset helper recurses" >&2
    exit 1
fi

block_fn="$(sed -n '/^int thread_block_kind(/,/^}/p' "$THREAD_C")"
grep -Fq 'registration->entries[0].object = wait_channel' <<<"$block_fn"
grep -Fq 'registration->entries[0].kind = (uint32_t)kind' <<<"$block_fn"
grep -Fq 'registration->entries[0].owns_reference = 1u' <<<"$block_fn"
grep -Fq 'registration->mode = PROS_WAIT_MODE_ANY' <<<"$block_fn"

wake_fn="$(sed -n '/^int thread_wake(/,/^}/p' "$THREAD_C")"
grep -Fq 'thread_wait_registration_reset(thread)' <<<"$wake_fn"
grep -Fq 'thread->wait_registration.entry_count > 1u' <<<"$wake_fn"
grep -Fq 'thread_wake(&probe) == 0' "$THREAD_C"
grep -Fq 'probe.state != PROS_THREAD_BLOCKED' "$THREAD_C"

grep -Fq 'thread_wait_registration_single_valid(' <<<"$wake_fn"
grep -Fq 'thread_wait_registration_matches(' "$THREAD_H"
grep -Fq 'thread_wait_registration_matches(' "$THREAD_C"
grep -Fq 'thread_wait_registration_matches(' "$ROOT/kernel/ipc.c"
ipc_validation="$(sed -n '/^static int ipc_channel_state_valid(/,/^}/p' "$ROOT/kernel/ipc.c")"
grep -Fq 'thread_wait_registration_matches(' <<<"$ipc_validation"
grep -Fq 'fake_waiter.wait_registration.entries[0].object = &channel' "$ROOT/kernel/ipc.c"
grep -Fq 'fake_waiter.wait_registration.entries[0].owns_reference = 1u' "$ROOT/kernel/ipc.c"
grep -Fq 'fake_waiter.wait_registration.entries[0].reserved[0] = 1u' "$ROOT/kernel/ipc.c"
grep -Fq 'ipc_channel_waiter_valid(&channel, &fake_waiter)' "$ROOT/kernel/ipc.c"
grep -Fq 'duplicate_ipc_waiter_accepted' "$ROOT/kernel/ipc.c"
grep -Fq 'channel->waiters[j] == waiter' "$ROOT/kernel/ipc.c"
grep -Fq 'duplicate_event_waiter_accepted' "$ROOT/kernel/event.c"
grep -Fq 'event->waiters[j] == waiter' "$ROOT/kernel/event.c"



grep -Fq 'thread_wait_registration_matches(' "$ROOT/kernel/event.c"
grep -Fq 'event_failed_wake_probe.wait_registration.entries[0].object = event' "$ROOT/kernel/event.c"
grep -Fq 'event_failed_wake_probe.wait_registration.entries[0].reserved[0] = 1u' "$ROOT/kernel/event.c"
grep -Fq 'event_waiter_valid(event, &event_failed_wake_probe)' "$ROOT/kernel/event.c"
grep -Fq 'duplicate_event_waiter_accepted' "$ROOT/kernel/event.c"

grep -Fq 'thread_wait_registration_multi_valid(&probe.wait_registration)' "$THREAD_C"
grep -Fq 'winner_index = 0u' "$THREAD_C"
grep -Fq 'completed = 1u' "$THREAD_C"
grep -Fq 'entries[1].reserved[2] = 1u' "$THREAD_C"
grep -Fq 'entry_count = PROS_THREAD_WAIT_OBJECTS_MAX + 1u' "$THREAD_C"
grep -Fq 'entries[2].kind = PROS_THREAD_WAIT_EVENT' "$THREAD_C"
grep -Fq 'entries[3].object =' "$THREAD_C"
grep -Fq 'entry_count = PROS_THREAD_WAIT_OBJECTS_MAX' "$THREAD_C"

preflight="$(sed -n '/^int thread_process_termination_preflight(/,/^}/p' "$THREAD_C")"
grep -Fq 'thread_wait_registration_single_valid(' <<<"$preflight"
grep -Fq 'thread_wait_registration_empty(' <<<"$preflight"
grep -Fq 'entry->owns_reference != 1u' "$THREAD_C"
grep -Fq 'thread_wait_registration_reset(thread)' "$THREAD_C"


# Deadline worker must validate descriptor + object-queue membership before
# dispatch, and retain failed wakeups for a later tick.
timeout_worker="$(sed -n '/^void thread_wait_timeout_tick(void)/,/^}/p' "$THREAD_C")"
grep -Fq 'thread_wait_registration_single_valid(' <<<"$timeout_worker"
grep -Fq 'ipc_channel_waiter_valid(' <<<"$timeout_worker"
grep -Fq 'event_waiter_valid(' <<<"$timeout_worker"
grep -Fq 'ipc_timeout_waiter(waiter, now)' <<<"$timeout_worker"
grep -Fq 'event_timeout_waiter(waiter, now)' <<<"$timeout_worker"
grep -Fq 'dispatch_rc < 0' <<<"$timeout_worker"
grep -Fq 'wait_timeout_retries' <<<"$timeout_worker"
grep -Fq 'wait_timeout_invalid' <<<"$timeout_worker"
grep -Fq 'thread_wait_timeout_completed_count' "$THREAD_C"
grep -Fq 'thread_wait_timeout_retry_count' "$THREAD_C"
grep -Fq 'thread_wait_timeout_invalid_count' "$THREAD_C"

# Deadline arithmetic is isolated and covered for infinity, zero, ceil-rounding
# and overflow saturation by the in-kernel timer self-test.
grep -Fq 'timer_deadline_from_ms(' "$TIMER_C"
grep -Fq 'timer_deadline_from_ms(100u, timer_hz, UINT64_MAX' "$TIMER_C"
grep -Fq 'timer_deadline_from_ms(100u, timer_hz, 0u' "$TIMER_C"
grep -Fq 'timer_deadline_from_ms(100u, 100u, 1u' "$TIMER_C"
grep -Fq 'timer_deadline_from_ms(UINT64_MAX - 1u, 1000u, 1u' "$TIMER_C"
grep -Fq 'timer_deadline_from_ms(100u, 1000u, UINT64_MAX - 1u' "$TIMER_C"
grep -Fq 'if (timer_selftest() != 0)' "$KERNEL_C"
grep -Fq 'PIT timer and deadline self-test passed' "$KERNEL_C"

echo "ProsenjitOS: generic wait-registration lifecycle invariants passed"

# The timeout regression must exercise the real worker on a registered waiter.
grep -Fq 'event_timeout_worker_selftest(&init_process, &worker_thread)' "$KERNEL_C"
grep -Fq 'waiter->wait_deadline_tick = timer_ticks() + 1u;' "$ROOT/kernel/event.c"
grep -Fq 'timer_dispatch(0);' "$ROOT/kernel/event.c"
grep -Fq 'thread_wait_timeout_completed_count() != completed_before + 1u' "$ROOT/kernel/event.c"
grep -Fq 'PROSENJIT_SYSCALL_ETIMEDOUT' "$ROOT/kernel/event.c"
grep -Fq 'result = -151;' "$ROOT/kernel/event.c"
grep -Fq 'result = -159;' "$ROOT/kernel/event.c"

grep -Fq 'ipc_timeout_worker_selftest(&worker_thread)' "$KERNEL_C"
grep -Fq 'return -211;' "$ROOT/kernel/ipc.c"
grep -Fq 'result = -251;' "$ROOT/kernel/ipc.c"
grep -Fq 'result = -260;' "$ROOT/kernel/ipc.c"
grep -Fq 'thread_wait_timeout_completed_count() != completed_before + 1u' "$ROOT/kernel/ipc.c"
grep -Fq 'channel.object.refcount != 1u' "$ROOT/kernel/ipc.c"
