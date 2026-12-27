#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$ROOT/kernel/thread.c"
P="$ROOT/kernel/process.c"
H="$ROOT/kernel/include/scheduler_cpu_admission.h"
ASM="$ROOT/kernel/context_switch.asm"
grep -q 'thread_runq_lock = PROS_TICKET_LOCK_INITIALIZER' "$T"
grep -q 'thread_stack_slot_lock' "$T"
grep -q 'thread_enqueue_locked' "$T"
grep -q 'thread_is_queued_locked' "$T"
grep -q 'thread_scheduler_cpu_execution_allowed' "$T"
grep -q 'pros_scheduler_cpu_admitted(kernel_cpu_current_local())' "$T"
grep -q 'pros_scheduler_cpu_admitted(kernel_cpu_current_local())' "$P"
grep -q 'thread_runq_lock_release(flags)' "$T"
grep -q 'thread_stack_slot_release(slot)' "$T"
test -s "$H"

# Per-CPU execution ownership is the production source of truth. Host-only
# compatibility globals must not leak into the freestanding kernel build.
grep -q '^static struct pros_thread \*host_current_thread;' "$T"
! grep -Eq '^static struct pros_thread \*current_thread;' "$T"
grep -q '__atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE)' "$T"
grep -q '__atomic_store_n(&cpu->current_thread' "$T"
grep -q 'thread_process_current_on_any_cpu(process)' "$T"

grep -q '^static struct pros_process \*host_current_process;' "$P"
! grep -Eq '^static struct pros_process \*current_process;' "$P"
grep -q '__atomic_load_n(&cpu->current_process, __ATOMIC_ACQUIRE)' "$P"
grep -q 'registry->cpus\[i\].current_process' "$P"
grep -q 'current_cpu_refs > 1u' "$P"

# A thread/stack cannot be reclaimed while any CPU still owns its execution,
# delayed-release slot, or TSS RSP0 mapping.
grep -q 'pending_thread_release' "$T"
grep -q 'thread_pending_release_begin(prev)' "$T"
grep -q 'thread_pending_release_cancel(prev)' "$T"
grep -q 'thread_finish_switch(void)' "$T"
grep -q 'thread_finish_switch' "$ASM"
grep -q 'thread_switch_completion_stack_top' "$T"
grep -q 'bootstrap_stack_top, __ATOMIC_ACQUIRE' "$T"
grep -q 'thread_current_bootstrap_stack_top(void)' "$T"
grep -q 'top = thread_current_bootstrap_stack_top()' "$T"
grep -q 'thread_switch_completion_stack_top' "$ROOT/kernel/idt.asm"
grep -q 'thread_dequeue' "$T"
grep -q 'thread_is_current_on_any_cpu(thread)' "$T"
grep -q 'kernel_stack_top' "$T"
grep -q 'thread_stack_active_on_any_cpu(thread)' "$T"
grep -q 'thread_is_current_on_any_cpu(thread)' "$T"

echo "smp_scheduler_lock_contract: PASS"
