#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ASM="$ROOT/kernel/idt.asm"
KERNEL="$ROOT/kernel/kernel.c"
DISPATCH="$ROOT/kernel/smp_ipi.c"
HEADER="$ROOT/kernel/include/smp_ipi.h"

for path in "$ASM" "$KERNEL" "$DISPATCH" "$HEADER"; do
    [[ -f "$path" ]] || {
        echo "::error::Missing SMP IPI receive-path source: $path"
        exit 1
    }
done

grep -Fq 'ISR_NO_ERROR 66' "$ASM"
! grep -Fq 'ISR_NO_ERROR 67' "$ASM"
grep -Fq 'global isr67' "$ASM"
grep -Fq 'mov rdi, 67' "$ASM"
grep -Fq 'call pros_smp_ipi_dispatch' "$ASM"
grep -Fq 'extern pros_smp_ipi_take_reschedule' "$ASM"
grep -Fq 'call pros_smp_ipi_take_reschedule' "$ASM"
grep -Fq 'call thread_schedule_interrupt_deferred' "$ASM"
grep -Fq 'call thread_switch_completion_stack_top' "$ASM"
grep -Fq 'call thread_finish_switch' "$ASM"
grep -Fq 'cmp qword [rbx + 120], 66' "$ASM"
grep -Fq 'je .isr_nmi_dispatch' "$ASM"
grep -Fq 'je .isr_ipi_dispatch' "$ASM"
grep -Fq 'jmp .isr_exception_dispatch' "$ASM"
grep -Fq 'idt_set_gate(66, isr66, 0)' "$KERNEL"
grep -Fq 'idt_set_gate(67, isr67, 0)' "$KERNEL"
grep -Fq 'kernel_cpu_lapic_probe' "$DISPATCH"
grep -Fq 'pros_apic_lapic_eoi' "$DISPATCH"
grep -Fq 'tlb_ipi_ack_generation' "$DISPATCH"
grep -Fq 'reschedule_pending' "$DISPATCH"

echo "SMP IPI receive/EOI and reschedule-context-switch contract passed (TLB vector 0x42; scheduler-aware reschedule vector 0x43)."
