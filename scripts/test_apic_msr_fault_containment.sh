#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ASM="$ROOT/kernel/idt.asm"
KERNEL="$ROOT/kernel/kernel.c"
APIC_HW="$ROOT/kernel/apic_hw.c"
PROBE_HEADER="$ROOT/kernel/include/apic_msr_probe.h"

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
grep -Fq 'pros_apic_rdmsr_safe(0x1Bu' "$KERNEL" || fail "kernel does not test IA32_APIC_BASE when CPUID advertises APIC"
grep -Fq 'pros_apic_wrmsr_safe(0x1Bu, 1ULL << 63)' "$KERNEL" || fail "kernel does not runtime-test reserved IA32_APIC_BASE bit rejection"
grep -Fq 'boot_cpu_features.has_apic' "$KERNEL" || fail "kernel does not distinguish APIC-enabled and APIC-disabled RDMSR expectations"
SELFTEST_BLOCK="$(awk '/^static int apic_msr_fault_containment_selftest/ { active=1 } active { print } active && /^}/ { exit }' "$KERNEL")"
grep -Fq 'if (!boot_cpu_features.has_apic)' <<<"$SELFTEST_BLOCK" || fail "self-test does not fail closed when CPUID.APIC is absent"
grep -Fq 'pros_apic_rdmsr_safe(0x1Bu, &apic_base_before)' <<<"$SELFTEST_BLOCK" || fail "baseline IA32_APIC_BASE read missing"
grep -Fq 'pros_apic_wrmsr_safe(0x1Bu, 1ULL << 63)' <<<"$SELFTEST_BLOCK" || fail "reserved IA32_APIC_BASE write probe missing"
grep -Fq 'pros_apic_rdmsr_safe(0x1Bu, &apic_base_after)' <<<"$SELFTEST_BLOCK" || fail "post-write IA32_APIC_BASE read-back missing"
grep -Fq 'pros_apic_msr_probe_classify(1, 0, write_rc, readback_rc' <<<"$SELFTEST_BLOCK" || fail "before/after value and MSR operation results are not validated"
grep -Fq 'PROS_APIC_MSR_PROBE_FAULT_REJECTED' "$PROBE_HEADER" || fail "exact #GP result classification missing"
grep -Fq 'PROS_APIC_MSR_PROBE_EMULATOR_IGNORED' "$PROBE_HEADER" || fail "emulator-ignored result classification missing"
grep -Fq 'PROS_APIC_MSR_PROBE_UNAVAILABLE' "$PROBE_HEADER" || fail "no-APIC unavailable result classification missing"

grep -Fq 'pros_apic_wrmsr_safe(0x1Bu, 1ULL << 63)' "$KERNEL" || fail "kernel does not runtime-test reserved IA32_APIC_BASE bit rejection"
grep -Fq 'mov rbx, rsi' "$ASM" || fail "RDMSR output pointer is not preserved in RBX"
grep -Fq 'mov ecx, edi' "$ASM" || fail "MSR index is not passed to RDMSR/WRMSR"

EXCEPTION_ENTRY="$(awk '/^isr_common:/ { active=1 } active { print } active && /iretq/ { exit }' "$ASM")"
for invariant in 'cld' 'push rbx' 'mov rbx, rsp' 'lea rdi, [rbx + 120]' 'and rsp, -16' 'call exception_dispatch' 'mov rsp, rbx' 'pop rbx'; do
    grep -Fq "$invariant" <<<"$EXCEPTION_ENTRY" || fail "exception entry stack-alignment invariant missing: $invariant"
done
if grep -Fq 'sub rsp, 8' <<<"$EXCEPTION_ENTRY"; then
    fail "exception entry still assumes a fixed incoming stack alignment"
fi


WRITE_BLOCK="$(awk '/^int pros_apic_write_base_msr/ { active=1 } active { print } active && /^}/ { exit }' "$APIC_HW")"
grep -Fq '!interrupts_disabled()' <<<"$WRITE_BLOCK" || fail "IA32_APIC_BASE write lacks IF=0 guard"
grep -Fq 'return PROS_APIC_EUNSUPPORTED' <<<"$WRITE_BLOCK" || fail "IA32_APIC_BASE write must remain disabled until the AP-online gate exists"
if grep -Eq 'pros_apic_(rdmsr|wrmsr)_safe' <<<"$WRITE_BLOCK"; then
    fail "IA32_APIC_BASE write reached privileged MSR access without an AP-online gate"
fi

LAPIC_INIT_BLOCK="$(awk '/^int pros_apic_lapic_initialize/ { active=1 } active { print } active && /^}/ { exit }' "$APIC_HW")"
grep -Fq 'registers[LAPIC_SVR / 4u] = svr & ~(1u << 8)' <<<"$LAPIC_INIT_BLOCK" || fail "LAPIC initialization must keep software delivery disabled"
if grep -Fq 'registers[LAPIC_SVR / 4u] = (1u << 8)' <<<"$LAPIC_INIT_BLOCK"; then
    fail "LAPIC initialization must not enable SVR before APIC IDT handlers exist"
fi

IOAPIC_MASK_BLOCK="$(awk '/^int pros_apic_ioapic_set_mask/ { active=1 } active { print } active && /^}/ { exit }' "$APIC_HW")"
grep -Fq 'if (!masked)' <<<"$IOAPIC_MASK_BLOCK" || fail "IOAPIC unmask path must fail closed until route admission exists"
grep -Fq 'return PROS_APIC_EUNSUPPORTED' <<<"$IOAPIC_MASK_BLOCK" || fail "IOAPIC unmask path lacks unsupported return"
if grep -Fq 'low &= ~IOAPIC_REDIR_MASK' <<<"$IOAPIC_MASK_BLOCK"; then
    fail "IOAPIC public mask helper still exposes an unmask path"
fi

echo "ProsenjitOS: APIC IA32_APIC_BASE exact-site #GP recovery, IF=0 guard, and fail-closed delivery gates passed"
