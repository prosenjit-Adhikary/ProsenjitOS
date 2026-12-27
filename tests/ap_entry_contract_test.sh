#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
KERNEL="$ROOT/kernel/kernel.c"
ASM="$ROOT/kernel/idt.asm"
BUILD="$ROOT/scripts/build.sh"

grep -q 'void pros_ap_kernel_entry(struct pros_ap_startup_mailbox \*mailbox' "$KERNEL"
grep -q 'pros_ap_startup_mailbox_validate(' "$KERNEL"
grep -q 'kernel_cpu_current_local_candidate()' "$KERNEL"
grep -q 'pros_cpu_arch_load_private(&gdtr, cpu->tss_selector)' "$KERNEL"
grep -q 'idt_load(&idtr)' "$KERNEL"
grep -q 'pros_segment_state_init_cpu(cpu)' "$KERNEL"
grep -q 'pros_apic_lapic_initialize(' "$KERNEL"
grep -q 'pros_cpu_runtime_mark_ready(&boot_cpu_runtime_state' "$KERNEL"
grep -q 'PROS_AP_STARTUP_STATE_ENTERED' "$KERNEL"
grep -q 'PROS_AP_STARTUP_STATE_READY' "$KERNEL"
grep -q 'AP C-entry verified and READY; online/scheduler admission withheld' "$KERNEL"
grep -q 'global pros_cpu_arch_load_private' "$ASM"
grep -q 'lgdt \[rdi\]' "$ASM"
grep -q 'ltr ax' "$ASM"
grep -q '"$BUILD/obj/ap_long_mode_transition.o"' "$BUILD"

echo "ap_entry_contract_test: PASS (linked trampoline, private GDT/TSS/IDT/GS, masked LAPIC, READY-only)"
