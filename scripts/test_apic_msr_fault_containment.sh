#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ASM="$ROOT/kernel/idt.asm"
KERNEL="$ROOT/kernel/kernel.c"
APIC_HW="$ROOT/kernel/apic_hw.c"

fail() { echo "APIC MSR fault-containment invariant failed: $1" >&2; exit 1; }
for symbol in pros_apic_rdmsr_safe pros_apic_rdmsr_fault_site pros_apic_rdmsr_fault_fixup pros_apic_wrmsr_safe pros_apic_wrmsr_fault_site pros_apic_wrmsr_fault_fixup; do
    grep -Fq "global $symbol" "$ASM" || fail "missing exported symbol $symbol"
done
grep -Fq 'rdmsr' "$ASM" || fail "RDMSR instruction missing"
grep -Fq 'wrmsr' "$ASM" || fail "WRMSR instruction missing"
grep -Fq 'frame[0] == 13u' "$KERNEL" || fail "exception dispatcher does not scope recovery to #GP"
grep -Fq 'frame[2] == (uint64_t)(uintptr_t)pros_apic_rdmsr_fault_site' "$KERNEL" || fail "RDMSR recovery is not RIP-exact"
grep -Fq 'frame[2] == (uint64_t)(uintptr_t)pros_apic_wrmsr_fault_site' "$KERNEL" || fail "WRMSR recovery is not RIP-exact"
grep -Fq 'frame[2] = (uint64_t)(uintptr_t)pros_apic_rdmsr_fault_fixup' "$KERNEL" || fail "RDMSR fixup target missing"
grep -Fq 'frame[2] = (uint64_t)(uintptr_t)pros_apic_wrmsr_fault_fixup' "$KERNEL" || fail "WRMSR fixup target missing"

WRITE_BLOCK="$(sed -n '/^int pros_apic_write_base_msr(/,/^}/p' "$APIC_HW")"
grep -Fq '!interrupts_disabled()' <<<"$WRITE_BLOCK" || fail "IA32_APIC_BASE write lacks IF=0 guard"
guard_line="$(grep -nF '!interrupts_disabled()' <<<"$WRITE_BLOCK" | head -n1 | cut -d: -f1)"
rdmsr_line="$(grep -nF 'pros_apic_rdmsr_safe' <<<"$WRITE_BLOCK" | head -n1 | cut -d: -f1)"
[[ -n "$guard_line" && -n "$rdmsr_line" && "$guard_line" -lt "$rdmsr_line" ]] || fail "IF=0 guard must precede MSR access"

echo "ProsenjitOS: APIC IA32_APIC_BASE exact-site #GP recovery and IF=0 write guard passed"
