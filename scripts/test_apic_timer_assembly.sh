#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
ASM="$ROOT/kernel/idt.asm"
KERNEL="$ROOT/kernel/kernel.c"
DISPATCH="$ROOT/kernel/apic_interrupt.c"
HEADER="$ROOT/kernel/include/apic_interrupt.h"

timer_isr="$(sed -n '/^isr_apic_timer:/,/^global isr_apic_error/p' "$ASM")"
common_isr="$(sed -n '/^apic_isr_common:/,/^isr32:/p' "$ASM")"

for token in \
    'push qword 0x40' \
    'call kernel_apic_interrupt_dispatch' \
    'call timer_should_preempt' \
    'call thread_schedule_interrupt' \
    'swapgs' \
    'iretq'; do
    grep -Fq "$token" <<<"$timer_isr" || {
        echo "LAPIC timer ISR is missing required frame/GS/scheduler operation: $token" >&2
        exit 1
    }
done

dispatch_line="$(grep -nF 'call kernel_apic_interrupt_dispatch' <<<"$timer_isr" | cut -d: -f1)"
preempt_line="$(grep -nF 'call timer_should_preempt' <<<"$timer_isr" | cut -d: -f1)"
schedule_line="$(grep -nF 'call thread_schedule_interrupt' <<<"$timer_isr" | cut -d: -f1)"
(( dispatch_line < preempt_line && preempt_line < schedule_line )) || {
    echo "LAPIC timer must dispatch/EOI before preemption and scheduler handoff" >&2
    exit 1
}
if grep -Eq 'pic_eoi_master|kernel_timer_irq_eoi' <<<"$timer_isr"; then
    echo "LAPIC timer ISR must never send a PIC EOI" >&2
    exit 1
fi
grep -Fq 'test qword [rbx + 144], 3' <<<"$timer_isr" || {
    echo "LAPIC timer ISR does not derive privilege from the saved CS" >&2
    exit 1
}
grep -Fq 'lea rdi, [rbx + 16]' <<<"$timer_isr" || {
    echo "LAPIC timer ISR does not pass the typed scheduler frame" >&2
    exit 1
}

for token in 'push qword 0xFE' 'push qword 0xFF' \
             'call kernel_apic_interrupt_dispatch' 'swapgs' 'iretq'; do
    grep -Fq "$token" "$ASM" || {
        echo "APIC error/spurious entry is missing required operation: $token" >&2
        exit 1
    }
done

for token in \
    'idt_set_gate(PROS_APIC_VECTOR_LAPIC_TIMER, isr_apic_timer, 0)' \
    'idt_set_gate(PROS_APIC_VECTOR_ERROR, isr_apic_error, 0)' \
    'idt_set_gate(PROS_APIC_VECTOR_SPURIOUS, isr_apic_spurious, 0)' \
    'kernel_apic_interrupt_dispatch(uint64_t *frame)' \
    'PROS_APIC_VECTOR_SPURIOUS'
do
    grep -Fq "$token" "$KERNEL" || {
        echo "Kernel APIC IDT/dispatcher integration is missing: $token" >&2
        exit 1
    }
done

grep -Fq 'controller->timer_callback(frame + 2)' "$DISPATCH" || {
    echo "APIC timer callback does not receive the saved GPR frame" >&2
    exit 1
}
[[ "$(grep -Fc 'pros_apic_lapic_eoi(' "$DISPATCH")" -eq 1 ]] || {
    echo "APIC dispatcher must centralize LAPIC EOI in exactly one helper" >&2
    exit 1
}
if grep -Eq 'pic_eoi_master|kernel_timer_irq_eoi' "$DISPATCH"; then
    echo "APIC dispatcher must not invoke PIC EOI" >&2
    exit 1
fi
grep -Fq 'vector == PROS_APIC_VECTOR_SPURIOUS' "$DISPATCH"
grep -Fq 'vector == PROS_APIC_VECTOR_ERROR' "$DISPATCH"
grep -Fq 'vector == PROS_APIC_VECTOR_LAPIC_TIMER' "$DISPATCH"
grep -Fq 'apic_dispatch_eoi(controller)' "$DISPATCH"
grep -Fq 'vector != PROS_APIC_VECTOR_SYSCALL' "$DISPATCH" || {
    echo "APIC dispatcher must reject the reserved syscall vector" >&2
    exit 1
}
grep -Fq 'pros_cpu_runtime_online_count(&boot_cpu_runtime_state) != 1u' "$KERNEL"
grep -Fq 'state == PROS_CPU_STARTING || state == PROS_CPU_ONLINE' "$KERNEL"
grep -Fq 'idt[PROS_APIC_VECTOR_LAPIC_TIMER].type_attr & 0x80u' "$KERNEL"
grep -Fq 'lapic_registers[0x320u / 4u] & (1u << 16)' "$KERNEL"

echo "LAPIC timer IDT/frame and APIC exactly-once EOI assembly contracts passed."
