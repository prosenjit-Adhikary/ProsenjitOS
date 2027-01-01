#!/usr/bin/env bash
set -euo pipefail
trap 'rc=$?; echo "::error::SMP scheduler contract assertion failed at line ${LINENO}: ${BASH_COMMAND} (exit ${rc})" >&2; exit "$rc"' ERR
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
KERNEL="$ROOT/kernel/kernel.c"
CPU_LOCAL="$ROOT/kernel/cpu_local.c"
CPU_LOCAL_H="$ROOT/kernel/include/cpu_local.h"
T="$ROOT/kernel/thread.c"
B="$ROOT/boot/entry.asm"
P="$ROOT/kernel/process.c"
H="$ROOT/kernel/include/scheduler_cpu_admission.h"
TH="$ROOT/kernel/include/thread.h"
AP="$ROOT/kernel/include/ap_cpu_prepare.h"
ASM="$ROOT/kernel/context_switch.asm"
grep -q 'thread_runq_lock = PROS_TICKET_LOCK_INITIALIZER' "$T"
grep -q 'thread_stack_slot_lock' "$T"
grep -q 'thread_enqueue_locked' "$T"
grep -q 'thread_is_queued_locked' "$T"
grep -q 'thread_scheduler_cpu_execution_allowed' "$T"
grep -q 'cpu_affinity_mask' "$T"
grep -q 'pros_scheduler_thread_cpu_allowed' "$T"
grep -q 'pros_scheduler_thread_cpu_allowed' "$H"
grep -q 'pros_scheduler_cpu_admitted(kernel_cpu_current_local())' "$T"
grep -q 'pros_scheduler_cpu_admitted(kernel_cpu_current_local())' "$P"
grep -Fq 'pros_cpu_local_timer_stats_snapshot_retry(' "$CPU_LOCAL"
grep -Fq 'uint32_t max_attempts' "$CPU_LOCAL"
grep -Fq 'pros_cpu_local_timer_stats_snapshot_retry(' "$CPU_LOCAL_H"
grep -Fq 'PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES' "$KERNEL"
grep -Fq 'PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES' "$KERNEL"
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
! grep -Fq 'current_cpu_refs > 1u' "$P"
grep -Fq 'PROS_PROCESS_REAP_ACTIVE' "$P"
grep -Fq 'PROS_PROCESS_REAP_RETRYABLE' "$P"
grep -Fq 'pros_smp_ipi_kick_online_cpus()' "$P"
grep -Fq 'thread_process_reapable(process)' "$P"
grep -Fq '__atomic_load_n(&process->object.refcount, __ATOMIC_ACQUIRE) == 2u' "$P"
grep -Fq 'process_thread_publish_begin(const struct pros_process *process' "$P"
grep -Fq 'process_thread_publish_end(uint64_t flags)' "$P"
grep -Fq 'process_thread_publish_begin(next->process, &process_flags)' "$T"
grep -Fq 'process_thread_publish_end(process_flags)' "$T"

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
grep -Fq 'pros_ap_cpu_bootstrap_stack_top_valid(top)' "$T"
grep -Fq 'pros_ap_cpu_bootstrap_stack_top_valid(top)' "$ROOT/kernel/kernel.c"
grep -Fq 'PROS_AP_CPU_PREPARE_LOW_BASE +' "$AP"
grep -Fq 'PROS_AP_CPU_BOOTSTRAP_STACK_BYTES' "$AP"
grep -Fq 'PROS_AP_CPU_PREPARE_LOW_LIMIT' "$AP"
grep -q 'top = thread_current_bootstrap_stack_top()' "$T"
grep -q 'thread_switch_completion_stack_top' "$ROOT/kernel/idt.asm"
grep -q 'thread_dequeue' "$T"
grep -q 'thread_is_current_on_any_cpu(thread)' "$T"
grep -q 'kernel_stack_top' "$T"
grep -q 'thread_stack_active_on_any_cpu(thread)' "$T"
grep -q 'thread_is_current_on_any_cpu(thread)' "$T"

# Cross-CPU user-handoff accounting must not lose simultaneous AP increments.
grep -Fq '__atomic_add_fetch(&user_user_handoff_count, 1u,' "$T"
grep -Fq '__ATOMIC_RELAXED)' "$T"
! grep -Fq '++user_user_handoff_count' "$T"
grep -Fq 'thread_set_user_handoff_probe(struct pros_process *process' "$ROOT/kernel/include/thread.h"
grep -Fq '__atomic_store_n(&user_handoff_probe_process, process, __ATOMIC_RELEASE)' "$T"
grep -Fq 'probe_process == prev->process' "$T"
grep -Fq '__atomic_add_fetch(probe, 1u, __ATOMIC_RELEASE)' "$T"
grep -Fq 'thread_set_user_handoff_probe(' "$ROOT/kernel/kernel.c"
grep -Fq '(volatile uint64_t *)(uintptr_t)user_data_page + 3u' "$ROOT/kernel/kernel.c"
grep -Fq 'process_handoffs < 2u' "$ROOT/kernel/kernel.c"
grep -Fq 'worker_started != 0xA5u' "$ROOT/kernel/kernel.c"
grep -Fq 'mov r15d, 0x10000000' "$B"
grep -Fq 'dec r15d' "$B"
grep -Fq 'cmp qword [r14 + 24], 2' "$B"
# Offset +16 is the IPC receive-length output and must not be reused for the probe.
grep -Fq 'lea rcx, [r14 + 16]' "$B"
python3 - "$B" <<'PY'
from pathlib import Path
import sys
source = Path(sys.argv[1]).read_text()
marker = source.find('cmp byte [r14 + 8], 0xA5')
count = source.find('cmp qword [r14 + 24], 2')
finish = source.find('mov rax, 2', count)
if min(marker, count, finish) < 0 or not marker < count < finish:
    raise SystemExit('user completion must wait for two scheduler-counted handoffs')
PY

grep -Fq 'cpu->is_bsp > 1u' "$H"
grep -Fq 'cpu->is_bsp == 1u' "$H"
grep -Fq 'cpu->ipi_ready, __ATOMIC_ACQUIRE' "$H"
grep -Fq 'cpu->bootstrap_stack_top != 0u' "$H"
grep -Fq 'thread_registry_lock = PROS_TICKET_LOCK_INITIALIZER' "$T"
grep -Fq 'thread_dequeue_pinned()' "$T"
grep -Fq 'pending_thread_acquire, __ATOMIC_ACQUIRE' "$T"
grep -Fq 'thread_pending_acquire_on_any_cpu_locked(thread)' "$T"
grep -Fq 'atomic_init(&thread->process, process)' "$T"
grep -Fq 'atomic_init(&thread->state, PROS_THREAD_NEW)' "$T"
grep -Fq 'atomic_init(&thread->wait_channel, NULL)' "$T"
grep -Fq 'registry->cpus[i].online' "$T"
grep -Fq 'This unpinned compatibility API is BSP/bootstrap-only.' "$T"
grep -Fq 'pending_thread_acquire = 0x3000u' "$ROOT/tests/cpu_local_test.c"
grep -Fq 'thread_pending_acquire_cancel(next, 1)' "$T"
grep -Fq 'thread_pending_interrupt_candidate_valid(next)' "$T"
grep -Fq 'thread_pending_acquire_matches_locked(thread)' "$T"

python3 - "$T" <<'PY'
from pathlib import Path
import sys

source = Path(sys.argv[1]).read_text()

def body(signature: str, last: bool = False) -> str:
    start = source.rfind(signature) if last else source.find(signature)
    if start < 0:
        raise SystemExit(f"missing scheduler function: {signature}")
    brace = source.find("{", start)
    depth = 0
    for pos in range(brace, len(source)):
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
            if depth == 0:
                return source[brace:pos + 1]
    raise SystemExit(f"unterminated scheduler function: {signature}")

for signature in ("int thread_set_state(", "int thread_enqueue("):
    function = body(signature)
    registry = function.find("thread_registry_lock_acquire()")
    pending = function.find("thread_pending_acquire_on_any_cpu_locked(thread)")
    runqueue = function.find("thread_runq_lock_acquire()")
    if min(registry, pending, runqueue) < 0 or not registry < pending < runqueue:
        raise SystemExit(f"{signature} must use registry -> pending-check -> runqueue order")

publish = body("static int thread_publish_current(", last=True)
process_lock = publish.find("process_thread_publish_begin(next->process, &process_flags)")
thread_lock = publish.find("thread_registry_lock_acquire()")
acquire = publish.find("thread_pending_acquire_matches_locked(next)")
state = publish.find("next->state != PROS_THREAD_READY")
runnable = publish.find("thread_process_runnable(next)")
switch = publish.find("pros_segment_state_switch(thread_current_local(), next)")
current = publish.find("thread_set_current_local(next)")
process_unlock = publish.rfind("process_thread_publish_end(process_flags)")
clear = publish.find("thread_pending_acquire_clear_locked(next)")
thread_unlock = publish.rfind("thread_registry_lock_release(registry_flags)")
if min(process_lock, thread_lock, acquire, state, runnable, switch, current,
       clear, thread_unlock, process_unlock) < 0 or not (
    process_lock < thread_lock < acquire < state < runnable < switch <
    current < clear < thread_unlock < process_unlock
):
    raise SystemExit("process admission must stay locked across the final thread publication (process -> thread lock order)")
PY
grep -Fq 'pending_thread_acquire' "$ROOT/kernel/include/cpu_local.h"
grep -Fq '_Atomic uint32_t state' "$ROOT/kernel/include/thread.h"
grep -Fq '_Atomic(void *) wait_channel' "$ROOT/kernel/include/thread.h"
grep -Fq '_Atomic uint8_t quarantined' "$ROOT/kernel/include/process.h"
registry_lock_calls="$(grep -Fc 'thread_registry_lock_acquire()' "$T")"
[[ "$registry_lock_calls" -ge 10 ]] || {
    echo "thread registry traversals/mutations lack SMP lock coverage" >&2
    exit 1
}
grep -Fq '__atomic_load_n(&process->reaping, __ATOMIC_ACQUIRE)' "$T"
grep -Fq 'int thread_cpu_has_user_process_current(const struct pros_cpu_local *cpu)' "$T"
for invariant in \
    'thread_registry_contains_locked(thread)' \
    'PROS_THREAD_OWNER_PROCESS' \
    'PROS_THREAD_RUNNING' \
    'PROS_INTERRUPT_FRAME_USER' \
    'user_interrupt_frame_storage' \
    'pending_thread_acquire' \
    'pending_thread_release'; do
    grep -Fq "$invariant" "$T" || {
        echo "missing per-CPU CPL3 ownership invariant: $invariant" >&2
        exit 1
    }
done

# AP admission must preflight the entire AP set, complete all runtime state
# transitions, and only then publish any CPU-local ONLINE bit.
K="$ROOT/kernel/kernel.c"
C="$ROOT/kernel/cpu_local.c"
CPU_TEST="$ROOT/tests/cpu_local_test.c"
BUILD="$ROOT/scripts/build.sh"

# LAPIC tick/EOI diagnostics are a coherent per-CPU snapshot, not unrelated
# atomic loads that may observe opposite sides of one timer interrupt update.
grep -Fq 'timer_stats_sequence, 1u, __ATOMIC_ACQ_REL' "$KERNEL"
grep -Fq 'timer_stats_sequence, 1u, __ATOMIC_RELEASE' "$KERNEL"
grep -Fq 'pros_cpu_local_timer_stats_snapshot_retry(' "$C"
grep -Fq 'timer_stats_max_attempts' "$C"
grep -Fq 'pros_cpu_local_validate_retry(' "$C"
grep -Fq 'pros_cpu_local_validate_retry(&registry, 512u)' "$CPU_TEST"
grep -Fq 'pros_cpu_local_validate_retry(&registry, 0u)' "$CPU_TEST"
grep -Fq 'pros_cpu_local_validate_retry(' "$KERNEL"
grep -Fq 'PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES' "$KERNEL"
python3 - "$KERNEL" <<'PY'
from pathlib import Path
import sys

source = Path(sys.argv[1]).read_text()
signature = "int kernel_lapic_timer_should_preempt(void)"
start = source.find(signature)
if start < 0:
    raise SystemExit("missing LAPIC timer preemption function")
brace = source.find("{", start)
depth = 0
for pos in range(brace, len(source)):
    if source[pos] == "{":
        depth += 1
    elif source[pos] == "}":
        depth -= 1
        if depth == 0:
            function = source[brace:pos + 1]
            break
else:
    raise SystemExit("unterminated LAPIC timer preemption function")

begin = function.find("timer_stats_sequence, 1u, __ATOMIC_ACQ_REL")
marker = function.find("timer_last_preempt_tick, ticks")
end = function.find("timer_stats_sequence, 1u, __ATOMIC_RELEASE")
if min(begin, marker, end) < 0 or not begin < marker < end:
    raise SystemExit("preemption marker must be published inside the timer snapshot sequence")
PY
grep -Fq 'timer_stats.eoi_count != timer_stats.ticks' "$C"
grep -Fq 'TIMER_STATS_STRESS_UPDATES 500000u' "$CPU_TEST"
grep -Fq 'timer_stats_concurrency_test()' "$CPU_TEST"
grep -Fq 'pthread_create(&reader' "$CPU_TEST"
grep -Fq 'gcc -std=c11 -Wall -Wextra -Werror -pthread' "$BUILD"

ap_admission="$(sed -n '/^static int kernel_ap_admit_ready_cpus(/,/^uint64_t kernel_exception_count/p' "$KERNEL")"
[[ -n "$ap_admission" ]] || {
    echo "AP admission function not found" >&2
    exit 1
}
for invariant in \
    'Phase 1: validate the complete AP set' \
    'Phase 2: advance every runtime record' \
    'Phase 3: every runtime transition succeeded' \
    'current_thread, __ATOMIC_ACQUIRE' \
    'current_process, __ATOMIC_ACQUIRE' \
    'pending_thread_acquire, __ATOMIC_ACQUIRE' \
    'pending_thread_release, __ATOMIC_ACQUIRE' \
    'scheduler_snapshot_ready' \
    'idle_cpu_count' \
    'expected_process_threads' \
    'observed_process_threads >= expected_process_threads' \
    'process_thread_count < expected_process_threads' \
    'thread_cpu_has_user_process_current(cpu)' \
    'AP scheduler admission states verified' \
    'pros_cpu_runtime_mark_online(' \
    '__atomic_store_n(&cpu->online, 1u, __ATOMIC_RELEASE)'; do
    grep -Fq "$invariant" <<<"$ap_admission" || {
        echo "missing AP admission hardening invariant: $invariant" >&2
        exit 1
    }
done
awk '
    /Phase 1: validate the complete AP set/ { preflight = NR }
    /Phase 2: advance every runtime record/ { lifecycle = NR }
    /Phase 3: every runtime transition succeeded/ { publish = NR }
    /pros_cpu_runtime_mark_online\(/ && !mark_online { mark_online = NR }
    /__atomic_store_n\(&cpu->online, 1u, __ATOMIC_RELEASE\)/ && !online { online = NR }
    END {
        if (!preflight || !lifecycle || !publish ||
            !(preflight < lifecycle && lifecycle < mark_online &&
              mark_online < publish && publish < online))
            exit 1
    }
' <<<"$ap_admission" || {
    echo "AP runtime transitions/ONLINE publication are not fully ordered" >&2
    exit 1
}
# Production native-root idle handoff must admit APs only with the exact
# authenticated init process/thread and a real CPL3 return frame. The test
# boot and host builds must not acquire this production-only callback.
grep -Fq 'process_state(&native_init_process) != PROS_PROCESS_READY' "$KERNEL"
grep -Fq 'native_init_thread.owner_kind != PROS_THREAD_OWNER_PROCESS' "$KERNEL"
grep -Fq 'atomic_load_explicit(&native_init_thread.process' "$KERNEL"
grep -Fq 'native_init_thread.interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER' "$KERNEL"
grep -Fq '&native_init_thread.user_interrupt_frame_storage' "$KERNEL"
grep -Fq 'int kernel_native_init_admit_idle_aps(void)' "$KERNEL"
python3 - "$KERNEL" "$T" <<'PY'
from pathlib import Path
import sys
kernel = Path(sys.argv[1]).read_text()
thread = Path(sys.argv[2]).read_text()
for signature in ("static int kernel_ap_admit_ready_cpus(",
                  "int kernel_native_init_admit_idle_aps(void)"):
    start = kernel.find(signature)
    if start < 0:
        raise SystemExit(f"missing production AP handoff function: {signature}")
    brace = kernel.find("{", start)
    depth = 0
    for pos in range(brace, len(kernel)):
        if kernel[pos] == "{": depth += 1
        elif kernel[pos] == "}":
            depth -= 1
            if depth == 0:
                body = kernel[brace:pos + 1]
                break
    else:
        raise SystemExit(f"unterminated function: {signature}")
    for invariant in ("process_state(&native_init_process)",
                      "native_init_thread.owner_kind",
                      "native_init_thread.process",
                      "PROS_INTERRUPT_FRAME_USER",
                      "user_interrupt_frame_storage"):
        if invariant not in body:
            raise SystemExit(f"{signature} misses authenticated init invariant: {invariant}")
start = thread.find("void thread_finish_switch(void)")
body = thread[start:]
if "#if !defined(PROSENJIT_HOST_TEST) && !defined(PROSENJIT_TEST_BOOT)" not in body:
    raise SystemExit("production idle-AP handoff is not excluded from host/test builds")
PY

# The AP scheduler admission consumes one process worker on each admitted AP.
# A distinct, already-mapped spare CPL3 worker must be enqueued only after that
# admission completes, otherwise all CPUs can own one user thread and leave the
# shared run queue empty before the timer-preemption regression begins.
grep -Fq 'worker_thread_4' "$KERNEL"
grep -Fq 'worker_stack_4_va = 0x0000008000010000ULL' "$KERNEL"
grep -Fq 'worker_stack_4_va <' "$KERNEL"
grep -Fq 'CPL3 spare process worker queued after AP admission' "$KERNEL"
grep -Fq 'CPL3 user-visible handoff probe published; process-local counter=0' "$KERNEL"
grep -Fq 'kernel_smp_runtime_process_teardown_verify' "$KERNEL"
grep -Fq 'kernel_smp_teardown_worker_entry' "$KERNEL"
grep -Fq 'SMP multi-CPU process/thread teardown and deferred stack reclamation passed' "$KERNEL"
grep -Fq 'pending_thread_acquire' "$KERNEL"
grep -Fq 'pending_thread_release' "$KERNEL"
grep -Fq 'thread->cpu_affinity_mask = 1ULL << cpu->logical_id' "$KERNEL"
grep -Fq 'thread_start_trampoline kernel stack base ABI offset changed' "$TH"
grep -Fq 'thread_start_trampoline kernel stack size ABI offset changed' "$TH"
grep -Fq 'mov rsp, rax' "$ROOT/kernel/context_switch.asm"
grep -Fq 'mov rax, [r12 + 336]' "$ROOT/kernel/context_switch.asm"
grep -Fq 'mov rcx, [r12 + 344]' "$ROOT/kernel/context_switch.asm"
grep -Fq 'frame->rflags = 0x2u;' "$T"
python3 - "$T" "$ROOT/kernel/context_switch.asm" <<'PY'
from pathlib import Path
import sys

thread_source = Path(sys.argv[1]).read_text()
asm_source = Path(sys.argv[2]).read_text()
frame_marker = "frame->rip = (uint64_t)(uintptr_t)thread_start_trampoline;"
frame_at = thread_source.find(frame_marker)
if frame_at < 0:
    raise SystemExit("missing interrupt-driven first-run trampoline frame")
frame_block = thread_source[frame_at:frame_at + 520]
if "frame->rflags = 0x2u;" not in frame_block:
    raise SystemExit("CPL0 first-run IRET frame must enter with IF clear")

start = asm_source.find("thread_start_trampoline:")
end = asm_source.find(".bad_initial_stack:", start)
if start < 0 or end < 0:
    raise SystemExit("missing first-run trampoline assembly")
entry = asm_source[start:end]
stack = entry.find("mov rsp, rax")
sti = entry.find("sti")
call = entry.find("call thread_bootstrap")
if min(stack, sti, call) < 0 or not stack < sti < call:
    raise SystemExit("first-run trampoline must install its owned stack before STI/C entry")
PY
! grep -Fq 'kernel_smp_thread_start_trace' "$ROOT/kernel/context_switch.asm"
! grep -Fq 'kernel_smp_thread_start_trace_next' "$KERNEL"
grep -Fq 'cli' "$ROOT/kernel/context_switch.asm"
grep -Fq '__atomic_compare_exchange_n(&exception_dispatch_active' "$KERNEL"
python3 - "$KERNEL" <<'PY'
from pathlib import Path
import sys

source = Path(sys.argv[1]).read_text()
stack_map = source.find('kernel_smp_map_private_user_stack(\n            &init_process, worker_stack_4_va)')
ap_admission = source.find('kernel_ap_admit_ready_cpus(expected_process_threads)')
reserve_worker = source.find('kernel_smp_prepare_user_worker_thread(\n            &worker_thread_4,')
marker = source.find('CPL3 spare process worker queued after AP admission')
if min(stack_map, ap_admission, reserve_worker, marker) < 0 or not (
    stack_map < ap_admission < reserve_worker < marker
):
    raise SystemExit('CPL3 scheduler spare-worker ordering is unsafe')
PY


# A woken thread may be queued while its previous CPU is still leaving the
# blocked syscall. It must remain non-dequeueable until both the CPU-local
# current slot and the deferred stack-release slot stop naming that thread.
# Also require the scheduler's local early-wake retry to happen only after the
# fresh USER frame is published, and before it searches the run queue.
python3 - "$T" <<'PY'
from pathlib import Path
import sys

source = Path(sys.argv[1]).read_text()

def body(signature: str) -> str:
    search_from = 0
    definitions = []
    while True:
        start = source.find(signature, search_from)
        if start < 0:
            break
        brace = source.find("{", start)
        semicolon = source.find(";", start)
        if semicolon >= 0 and semicolon < brace:
            search_from = start + len(signature)
            continue  # Skip a forward declaration.
        depth = 0
        for pos in range(brace, len(source)):
            if source[pos] == "{":
                depth += 1
            elif source[pos] == "}":
                depth -= 1
                if depth == 0:
                    definitions.append(source[brace:pos + 1])
                    search_from = pos + 1
                    break
        else:
            raise SystemExit(f"unterminated SMP wake/dequeue function: {signature}")
    if not definitions:
        raise SystemExit(f"missing SMP wake/dequeue function: {signature}")
    # HOST_TEST and freestanding implementations may be separate definitions;
    # the production implementation is the last conditional definition.
    return definitions[-1]

current = body("static int thread_is_current_on_any_cpu(")
for slot in ("current_thread", "pending_thread_release", "pending_thread_acquire"):
    if slot not in current:
        raise SystemExit(f"current-CPU exclusion omits {slot}")

dequeue = body("static struct pros_thread *thread_dequeue_locked(")
if "while (thread && (thread_is_current_on_any_cpu(thread) ||" not in dequeue:
    raise SystemExit("run-queue dequeue must skip threads still executing/on transition slots")
if "pros_scheduler_thread_cpu_allowed(thread->cpu_affinity_mask" not in dequeue:
    raise SystemExit("run-queue dequeue must enforce the candidate thread CPU-affinity mask")
if not (dequeue.find("thread_is_current_on_any_cpu(thread)") <
        dequeue.find("pros_scheduler_thread_cpu_allowed") <
        dequeue.find("runq_head = thread->next") <
        dequeue.find("thread->next = 0")):
    raise SystemExit("execution ownership and CPU-affinity exclusions must precede queue unlink")

wake = body("int thread_wake(")
for token in ("thread_runq_lock_acquire()", "thread_enqueue_locked(thread, 1)",
              "thread_runq_lock_release(flags)", "pros_smp_ipi_kick_online_cpus()"):
    if token not in wake:
        raise SystemExit(f"thread_wake is missing ordering element: {token}")
enqueue = wake.find("thread_enqueue_locked(thread, 1)")
unlock = wake.find("thread_runq_lock_release(flags)", enqueue)
kick = wake.find("pros_smp_ipi_kick_online_cpus()", unlock)
if min(enqueue, unlock, kick) < 0 or not (enqueue < unlock < kick):
    raise SystemExit("wake notification must follow visible queue publication and success-path lock release")

scheduler = body("static struct pros_interrupt_frame *thread_schedule_interrupt_internal(")
frame = scheduler.find("__atomic_store_n(&prev->interrupt_frame, saved_frame")
kind = scheduler.find("__atomic_store_n(&prev->interrupt_frame_kind, (uint32_t)frame_kind")
retry = scheduler.find("ipc_channel_wake_one(")
dequeue_pick = scheduler.find("thread_dequeue_pinned()")
release = scheduler.find("thread_pending_release_begin(prev)")
if min(frame, kind, retry, dequeue_pick, release) < 0 or not (
    frame < kind < retry < dequeue_pick < release
):
    raise SystemExit("blocked IPC retry must follow saved USER-frame publication and precede run-queue selection/stack release")

pending_release = body("static int thread_pending_release_begin(struct pros_thread *thread)")
if "pending_thread_release" not in pending_release or "__ATOMIC_RELEASE" not in pending_release:
    raise SystemExit("old CPU stack ownership must be release-published before detaching current state")

finish = body("void thread_finish_switch(void)")
if not ("current == pending" in finish and
        "pending_thread_release" in finish and
        "__ATOMIC_RELEASE" in finish):
    raise SystemExit("deferred stack release must verify current CPU no longer owns the old thread")

print("smp_wake_dequeue_lifetime_contract: PASS")
PY

echo "smp_scheduler_lock_contract: PASS"

# Production bootstrap retirement closes owner-thread admission before stacks are reclaimed.
grep -Fq 'thread_bootstrap_admission_closed_locked(process)' "$T"
grep -Fq 'thread_bootstrap_retired_process, retire_process' "$T"
grep -Fq 'current_process == (uint64_t)(uintptr_t)process' "$T"
grep -Fq 'thread_bootstrap_admission_closed_locked(saved_process)' "$T"

# The final thread-registry publication must recheck the retirement fence.
test "$(grep -c 'thread_bootstrap_admission_closed_locked(process)' "$T")" -ge 2

# Latest native-root scheduler admission keeps /init on the BSP and admits APs
# only after bootstrap/test stacks are reclaimed.
grep -Fq 'kernel_native_init_admit_idle_aps()' "$T"
grep -Fq 'native_init_thread.cpu_affinity_mask' "$KERNEL"
test "$(grep -c 'thread_bootstrap_admission_closed_locked(process)' "$T")" -ge 2

# IPC wait/wake uses one lock direction: channel -> scheduler run queue. The
# interrupt scheduler retries IPC only after publishing the USER frame and
# without holding the run-queue lock, preventing a channel/runqueue inversion.
python3 - "$ROOT/kernel/ipc.c" "$T" <<'PY'
from pathlib import Path
import sys

ipc = Path(sys.argv[1]).read_text()
thread = Path(sys.argv[2]).read_text()

def body(source, signature):
    start = source.find(signature)
    if start < 0:
        raise SystemExit(f"missing lock-order function: {signature}")
    brace = source.find("{", start)
    depth = 0
    for pos in range(brace, len(source)):
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
            if depth == 0:
                return source[brace:pos + 1]
    raise SystemExit(f"unterminated lock-order function: {signature}")

wake = body(ipc, "static int ipc_channel_wake_one_locked(")
loop = wake.find("for (uint32_t i = 0u; i < channel->waiter_count; ++i)")
retry = wake.find("int rc = thread_wake(channel->waiters[i])")
defer = wake.find("if (rc > 0)")
reject = wake.find("if (rc < 0)")
remove = wake.find("channel->waiters[--channel->waiter_count] = 0")
if min(loop, retry, defer, reject, remove) < 0 or not (
    loop < retry < defer < reject < remove
):
    raise SystemExit("IPC wake must retain deferred FIFO head, skip rejected waiters, and unlink only a successful wake")
if "return 1;" not in wake[defer:reject] or "continue;" not in wake[reject:remove]:
    raise SystemExit("deferred IPC waiter must remain FIFO head; rejected waiter must not block later receivers")

send = body(ipc, "int ipc_channel_send(")
wake_one = body(ipc, "int ipc_channel_wake_one(")
if "ipc_channel_wake_one_locked(channel)" not in send or "ipc_channel_wake_one_locked(channel)" not in wake_one:
    raise SystemExit("IPC send and scheduler retry must share the same waiter-selection policy")
if "thread_wake(" in send or "thread_wake(" in wake_one:
    raise SystemExit("IPC public paths must not bypass the channel-locked waiter-selection helper")

scheduler = body(thread, "static struct pros_interrupt_frame *thread_schedule_interrupt_internal(")
frame = scheduler.find("__atomic_store_n(&prev->interrupt_frame, saved_frame")
kind = scheduler.find("__atomic_store_n(&prev->interrupt_frame_kind, (uint32_t)frame_kind")
retry = scheduler.find("ipc_channel_wake_one(")
runq = scheduler.find("thread_runq_lock_acquire()")
dequeue = scheduler.find("thread_dequeue_pinned()")
if min(frame, kind, retry, dequeue) < 0 or not frame < kind < retry < dequeue:
    raise SystemExit("scheduler IPC retry must follow frame publication and precede dequeue")
if runq >= 0 and runq < retry:
    raise SystemExit("scheduler must not hold run-queue lock while acquiring an IPC channel lock")

cancel = body(thread, "static void thread_cancel_ipc_wait(")
if "ipc_channel_cancel_waiter(" not in cancel:
    raise SystemExit("thread teardown must release IPC waiter registration/pin")

print("smp_ipc_waiter_lock_order_contract: PASS")
PY
