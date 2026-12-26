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
grep -Fq 'ISR_NO_ERROR 67' "$ASM"
grep -Fq 'cmp qword [rbx + 120], 66' "$ASM"
grep -Fq 'cmp qword [rbx + 120], 67' "$ASM"
grep -Fq 'je .isr_nmi_dispatch' "$ASM"
grep -Fq 'je .isr_ipi_dispatch' "$ASM"
grep -Fq 'jmp .isr_exception_dispatch' "$ASM"
grep -Fq 'call pros_smp_ipi_dispatch' "$ASM"
grep -Fq 'idt_set_gate(PROS_APIC_VECTOR_TLB_SHOOTDOWN, isr66, 0)' "$KERNEL"
grep -Fq 'idt_set_gate(PROS_APIC_VECTOR_RESCHEDULE, isr67, 0)' "$KERNEL"
grep -Fq 'kernel_cpu_lapic_probe' "$DISPATCH"
grep -Fq 'pros_apic_lapic_eoi' "$DISPATCH"
grep -Fq 'tlb_ipi_ack_generation' "$DISPATCH"
grep -Fq 'reschedule_pending' "$DISPATCH"

echo "SMP IPI IDT receive/EOI source contract passed (vectors 0x42/0x43; LAPIC software delivery remains disabled)."
