#!/usr/bin/env bash
set -euo pipefail
exec 2>&1
set -x
trap 'rc=$?; echo "::error::segment-state contract failed at line ${LINENO}: ${BASH_COMMAND} (exit ${rc})" >&2; exit "$rc"' ERR

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ASM="$ROOT/kernel/idt.asm"
BOOT="$ROOT/boot/entry.asm"
KERNEL="$ROOT/kernel/kernel.c"
PROCESS="$ROOT/kernel/process.c"
THREAD="$ROOT/kernel/thread.c"
SYSCALL="$ROOT/kernel/syscall.c"

for path in "$ASM" "$BOOT" "$KERNEL" "$THREAD" "$SYSCALL"; do
    [[ -f "$path" ]] || { echo "missing $path" >&2; exit 1; }
done

section() {
    local file="$1" start="$2" end="$3"
    sed -n "/^$start$/,/^$end$/p" "$file"
}

syscall_isr="$(section "$ASM" 'isr128:' 'isr32:')"
timer_isr="$(section "$ASM" 'isr32:' '%macro ISR_NO_ERROR 1')"
keyboard_isr="$(section "$ASM" 'isr33:' 'idt_load:')"
common_isr="$(section "$ASM" 'isr_common:' 'global pros_apic_rdmsr_safe')"
user_entry="$(section "$BOOT" 'enter_user_mode:' 'user_mode_exit_trampoline:')"

grep -Fq 'test qword [rbx + 128], 3' <<<"$syscall_isr"
grep -Fq 'swapgs' <<<"$syscall_isr"
grep -Fq 'test qword [rsp + 8], 3' <<<"$syscall_isr"
grep -Fq '.syscall_iret:' <<<"$syscall_isr"
grep -Fq 'cmp qword [rax], 0xFFFFFFFFFFFFFF01' <<<"$syscall_isr"
grep -Fq 'mov qword [rax], 0' <<<"$syscall_isr"
awk '
    /^\.syscall_restore_switched:/ { switched = 1; next }
    switched && /jmp \.syscall_iret_selected/ { found = 1; exit }
    switched && /^\.syscall_check_exit:/ { exit 1 }
    END { if (!found) exit 1 }
' <<<"$syscall_isr" || {
    echo "switched thread RAX must bypass the syscall exit sentinel check" >&2
    exit 1
}

grep -Fq 'test qword [rbx + 144], 3' <<<"$timer_isr"
grep -Fq 'swapgs' <<<"$timer_isr"
grep -Fq 'add rsp, 16' <<<"$timer_isr"
grep -Fq 'test qword [rsp + 8], 3' <<<"$timer_isr"
! grep -Fq 'add rsp, 24' <<<"$timer_isr" || {
    echo "timer no-switch path must preserve saved RAX" >&2
    exit 1
}

grep -Fq 'test qword [rbx + 128], 3' <<<"$keyboard_isr"
grep -Fq 'swapgs' <<<"$keyboard_isr"
grep -Fq 'test qword [rsp + 8], 3' <<<"$keyboard_isr"

grep -Fq 'mov ecx, 0xC0000101' <<<"$common_isr"
grep -Fq 'rdmsr' <<<"$common_isr"
grep -Fq '.isr_invalid_gs_halt:' <<<"$common_isr"
grep -Fq 'cmp qword [rbx + 120], 2' <<<"$common_isr"
grep -Fq 'call nmi_dispatch' <<<"$common_isr"
grep -Fq 'cmp qword [rbx + 136], r14' <<<"$common_isr"
grep -Fq 'swapgs' <<<"$common_isr"

grep -Fq 'cli' <<<"$user_entry"
grep -Fq 'swapgs' <<<"$user_entry"
grep -Fq 'iretq' <<<"$user_entry"
grep -Fq 'or qword [rsp], 0x200' <<<"$user_entry" || {
    echo "CPL3 entry must enable IF only after validated user frames are published" >&2
    exit 1
}
grep -Fq 'worker_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER' "$KERNEL"
grep -Fq 'thread_user_user_handoff_count()' "$KERNEL"
grep -Fq 'user_preempt_worker_entry' "$BOOT"

# Firmware-provided segment bases must be cleared before the IDT is loaded.
grep -Fq 'mov ecx, 0xC0000100' "$BOOT"
grep -Fq 'mov ecx, 0xC0000101' "$BOOT"
grep -Fq 'mov ecx, 0xC0000102' "$BOOT"
grep -Fq 'and rax, ~(1 << 16)' "$BOOT"
grep -Fq 'mov [tss64 + 36], rax' "$BOOT"
grep -Fq 'mov [tss64 + 44], rax' "$BOOT"
grep -Fq 'mov [tss64 + 52], rax' "$BOOT"
grep -Fq 'mov word [tss64 + 102], 104' "$BOOT"
grep -Fq 'idt_set_gate(8, handlers[8], 2)' "$KERNEL"
grep -Fq 'idt_set_gate(14, handlers[14], 3)' "$KERNEL"

grep -Fq 'idt_set_gate(2, handlers[2], 1)' "$KERNEL"
grep -Fq 'void nmi_dispatch(uint64_t *frame)' "$KERNEL"
grep -Fq 'pros_segment_state_init_cpu' "$KERNEL"
grep -Fq 'pros_segment_state_selftest' "$KERNEL"
grep -Fq 'pros_segment_state_thread_switch_selftest' "$KERNEL"
grep -Fq 'pros_segment_state_validate_current_thread' "$SYSCALL"
grep -Fq 'current->owner_kind != PROS_THREAD_OWNER_PROCESS' "$SYSCALL"
grep -Fq 'if ((cpu_frame[1] & 3u) == 3u && !syscall_entry_stack_verified)' "$SYSCALL"
grep -Fq 'initial_user_thread->process != &init_process' "$KERNEL"
grep -Fq 'process_current() != &init_process' "$KERNEL"
grep -Fq '__atomic_load_n(&initial_cpu->current_thread' "$KERNEL"
grep -Fq '__atomic_load_n(&initial_cpu->current_process' "$KERNEL"
grep -Fq 'sidt %0' "$KERNEL"
grep -Fq 'idt[IDT_ENTRIES] __attribute__((aligned(4096)))' "$KERNEL"
grep -Fq 'pros_segment_state_switch(thread_current_local(), next)' "$THREAD"
grep -Fq 'struct pros_thread *current = thread_current_local();' "$THREAD"
grep -Fq 'pros_segment_state_detach_current(current)' "$THREAD"
grep -Fq 'thread_irq_save_disable' "$THREAD"
grep -Fq 'thread_activate_bootstrap_stack_or_halt' "$THREAD"
grep -Fq 'movq %0, %%rsp' "$THREAD"
grep -Fq 'andq $-16, %%rsp' "$THREAD"
grep -Fq 'process_set_current(0);' "$THREAD"
grep -Fq 'if (process_current() != 0)' "$THREAD"
[[ "$(grep -Fc 'thread_park_on_bootstrap_stack();' "$THREAD")" -ge 5 ]] || {
    echo "blocked/dead scheduler paths must park on the bootstrap stack" >&2
    exit 1
}
! grep -Fq '(void)thread_activate_bootstrap_stack' "$THREAD" || {
    echo "bootstrap RSP0 restore failures must not be ignored" >&2
    exit 1
}
grep -Fq 'pros_cpu_topology_build_bsp' "$KERNEL"
grep -Fq 'kernel_cpu_current_local_candidate' "$KERNEL"
grep -Fq 'pros_cpu_arch_set_rsp0' "$KERNEL"
grep -Fq 'kernel_cpu_set_kernel_stack' "$KERNEL"
grep -Fq '__atomic_store_n(&cpu->current_thread' "$THREAD"
grep -Fq '__atomic_load_n(&cpu->current_thread, __ATOMIC_ACQUIRE)' "$THREAD"
grep -Fq 'kernel_cpu_set_current_process(next)' "$PROCESS"
grep -Fq 'process_irq_save_disable' "$PROCESS"
grep -Fq 'process_irq_restore' "$PROCESS"
grep -Fq '__atomic_store_n(&cpu->current_process' "$KERNEL"
grep -Fq '__atomic_load_n(&cpu->current_process, __ATOMIC_ACQUIRE)' "$PROCESS"

echo "ProsenjitOS: GS_BASE/SWAPGS syscall, timer, keyboard, exception and paranoid NMI invariants passed"
